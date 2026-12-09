/* Key decoding and raw mode; see term.h. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include "tui/term.h"

#include "tui/width.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#define PASTE_END "\x1b[201~"
#define PASTE_END_LEN 6
#define REPLY_MAX 4096 /* an OSC or DCS reply still unterminated after this many bytes is dropped */

struct tui_keys {
    char *in; /* bytes not yet consumed: an incomplete sequence */
    size_t in_n, in_cap;
    tui_key *q; /* decoded keys waiting for tui_keys_next */
    size_t q_head, q_n, q_cap;
    int in_paste;
    int stale; /* consecutive flushes that found the same incomplete input */
    char *paste; /* paste content so far */
    size_t paste_n, paste_cap;
    unsigned char alt[16]; /* bit per ASCII character: Alt+it is a key (tui_keys_alt_letters) */
    int expect;            /* string replies are expected (tui_keys_expect) */
    tui_term_replies rep;
};

tui_keys *tui_keys_new(void)
{
    tui_keys *k = calloc(1, sizeof(tui_keys));
    if (k)
        k->rep.light = k->rep.focus = k->rep.alt_scroll = k->rep.cluster = k->rep.kitty = k->rep.program_status = -1;
    return k;
}

const tui_term_replies *tui_keys_replies(const tui_keys *k)
{
    return &k->rep;
}

void tui_keys_expect(tui_keys *k, int on)
{
    k->expect = on;
    k->stale = 0;
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* w hex digits at s as a fraction of their full scale; -1 when one is not a digit. */
static double hex_channel(const char *s, size_t w)
{
    long v = 0;
    for (size_t j = 0; j < w; j++) {
        int h = hex_digit(s[j]);
        if (h < 0)
            return -1;
        v = v * 16 + h;
    }
    return (double)v / (double)((1L << (4 * w)) - 1);
}

static int color_spec_channels(const char *s, size_t n, double ch[3])
{
    size_t i;
    int alpha = 0;
    if (!s || n == 0)
        return -1;
    if (n > 1 && s[0] == '#') {
        size_t w = (n - 1) / 3;
        if ((n - 1) % 3 || w < 1 || w > 4)
            return -1;
        for (int c = 0; c < 3; c++)
            if ((ch[c] = hex_channel(s + 1 + (size_t)c * w, w)) < 0)
                return -1;
    } else {
        if (n > 5 && memcmp(s, "rgba:", 5) == 0)
            i = 5, alpha = 1;
        else if (n > 4 && memcmp(s, "rgb:", 4) == 0)
            i = 4;
        else
            return -1;
        for (int c = 0; c < 3; c++) {
            size_t w = 0;
            while (i + w < n && s[i + w] != '/')
                w++;
            if (w < 1 || w > 4 || (ch[c] = hex_channel(s + i, w)) < 0)
                return -1;
            i += w;
            if (c < 2 || alpha) {
                if (i >= n || s[i] != '/')
                    return -1;
                i++;
            }
        }
        if (alpha) {
            size_t w = n - i;
            if (w < 1 || w > 4 || hex_channel(s + i, w) < 0)
                return -1;
        } else if (i != n) {
            return -1;
        }
    }
    return 0;
}

static tui_rgb channels_to_rgb(const double ch[3])
{
    tui_rgb rgb;
    rgb.r = (unsigned char)(int)(ch[0] * 255.0 + 0.5);
    rgb.g = (unsigned char)(int)(ch[1] * 255.0 + 0.5);
    rgb.b = (unsigned char)(int)(ch[2] * 255.0 + 0.5);
    return rgb;
}

int tui_color_spec_rgb(const char *s, size_t n, tui_rgb *out)
{
    double ch[3];
    if (color_spec_channels(s, n, ch) != 0)
        return -1;
    if (out)
        *out = channels_to_rgb(ch);
    return 0;
}

int tui_color_spec_light(const char *s, size_t n)
{
    double ch[3];
    if (color_spec_channels(s, n, ch) != 0)
        return -1;
    return 0.299 * ch[0] + 0.587 * ch[1] + 0.114 * ch[2] > 0.5;
}

/* An OSC reply's body (between ESC ] and its terminator). */
static void on_osc(tui_keys *k, const char *p, size_t n)
{
    if (n > 3 && memcmp(p, "10;", 3) == 0) {
        tui_rgb rgb;
        if (tui_color_spec_rgb(p + 3, n - 3, &rgb) == 0) {
            k->rep.palette.has_fg = 1;
            k->rep.palette.fg = rgb;
            k->rep.seq++;
        }
    } else if (n > 3 && memcmp(p, "11;", 3) == 0) {
        double ch[3];
        if (color_spec_channels(p + 3, n - 3, ch) == 0) {
            k->rep.light = 0.299 * ch[0] + 0.587 * ch[1] + 0.114 * ch[2] > 0.5;
            k->rep.palette.has_bg = 1;
            k->rep.palette.bg = channels_to_rgb(ch);
            k->rep.seq++;
        }
    } else if (n > 2 && memcmp(p, "4;", 2) == 0) {
        size_t i = 2;
        int updated = 0;
        while (i < n) {
            int idx = 0;
            size_t digits = 0;
            while (i < n && p[i] >= '0' && p[i] <= '9') {
                if (digits < 2)
                    idx = idx * 10 + (p[i] - '0');
                digits++;
                i++;
            }
            if (digits == 0 || digits > 2 || idx < 0 || idx > 15 || i >= n || p[i] != ';')
                break;
            i++;
            size_t start = i;
            while (i < n && p[i] != ';')
                i++;
            tui_rgb rgb;
            if (tui_color_spec_rgb(p + start, i - start, &rgb) != 0)
                break;
            k->rep.palette.ansi[idx] = rgb;
            k->rep.palette.ansi_mask |= (1u << (unsigned)idx);
            updated = 1;
            if (i < n && p[i] == ';')
                i++;
        }
        if (updated)
            k->rep.seq++;
    } else if (n >= 6 && memcmp(p, "7501;?", 6) == 0 && (n == 6 || p[6] == ':' || p[6] == ';')) {
        k->rep.program_status = 1;
        k->rep.seq++;
    }
}

size_t tui_term_done_signal(char *out, size_t cap, int focus, long turn_ms, const char *what)
{
    const char *term = getenv("TERM"), *vte = getenv("VTE_VERSION");
    int n;
    if (cap)
        out[0] = '\0';
    if (focus == 1 || (focus < 0 && turn_ms < TUI_DONE_UNKNOWN_FOCUS_MS))
        return 0;
    /* One notification sequence, never both: Ghostty has both and would show two. */
    if ((vte && *vte) || (term && strncmp(term, "foot", 4) == 0))
        n = snprintf(out, cap, "\a\x1b]777;notify;pic;%s\x1b\\", what);
    else
        n = snprintf(out, cap, "\a\x1b]9;pic: %s\x1b\\", what);
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

size_t tui_term_progress(char *out, size_t cap, int active)
{
    const char *term = getenv("TERM");
    int n;
    if (cap)
        out[0] = '\0';
    if (!term || !*term || strcmp(term, "dumb") == 0)
        return 0;
    n = snprintf(out, cap, active ? "\x1b]9;4;3\x07" : "\x1b]9;4;0\x07");
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

static size_t term_b64(const unsigned char *in, size_t n, char *out)
{
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = (unsigned)in[i] << 16 | (i + 1 < n ? (unsigned)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        out[o++] = b64[(v >> 18) & 63];
        out[o++] = b64[(v >> 12) & 63];
        out[o++] = i + 1 < n ? b64[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < n ? b64[v & 63] : '=';
    }
    out[o] = '\0';
    return o;
}

size_t tui_term_program_status(char *out, size_t cap, const char *state, const char *kind, const char *msg)
{
    int is_clear = 0, is_blocked = 0, n;
    const char *use_kind = NULL;
    char clean[121], b64[168];
    size_t clen = 0;
    if (cap)
        out[0] = '\0';
    if (!state || !*state)
        return 0;
    if (strcmp(state, "clear") == 0) {
        is_clear = 1;
    } else if (strcmp(state, "blocked") == 0) {
        is_blocked = 1;
    } else if (strcmp(state, "idle") != 0 && strcmp(state, "working") != 0 && strcmp(state, "done") != 0 &&
               strcmp(state, "error") != 0) {
        return 0;
    }
    if (is_clear) {
        n = snprintf(out, cap, "\x1b]7501;state=clear\x1b\\");
        if (n <= 0 || (size_t)n >= cap) {
            if (cap)
                out[0] = '\0';
            return 0;
        }
        return (size_t)n;
    }
    if (is_blocked && kind &&
        (strcmp(kind, "permission") == 0 || strcmp(kind, "question") == 0 || strcmp(kind, "auth") == 0)) {
        use_kind = kind;
    }
    if (msg && *msg) {
        /* OSC 7501 terminals reject reports whose decoded msg contains any control character. */
        int last_space = 1, truncated = 0;
        for (const unsigned char *p = (const unsigned char *)msg; *p; p++) {
            unsigned char c = *p;
            if (c == 0xC2 && p[1] >= 0x80 && p[1] <= 0x9F) {
                p++;
                continue;
            }
            if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
                if (!last_space) {
                    if (clen + 1 >= sizeof clean) {
                        truncated = 1;
                        break;
                    }
                    clean[clen++] = ' ';
                    last_space = 1;
                }
            } else if (c >= 0x20 && c != 0x7f) {
                if (clen + 1 >= sizeof clean) {
                    truncated = 1;
                    break;
                }
                clean[clen++] = (char)c;
                last_space = 0;
            }
        }
        if (truncated && clen > 0 && ((unsigned char)clean[clen - 1] & 0x80) != 0) {
            size_t start = clen - 1;
            while (start > 0 && ((unsigned char)clean[start] & 0xC0) == 0x80)
                start--;
            unsigned char lead = (unsigned char)clean[start];
            size_t need = (lead & 0xE0) == 0xC0   ? 2
                          : (lead & 0xF0) == 0xE0 ? 3
                          : (lead & 0xF8) == 0xF0 ? 4
                                                  : 0;
            if (need == 0 || clen - start < need)
                clen = start;
        }
        while (clen > 0 && clean[clen - 1] == ' ')
            clen--;
        clean[clen] = '\0';
        if (clen > 0)
            (void)term_b64((const unsigned char *)clean, clen, b64);
    }
    if (use_kind && clen > 0)
        n = snprintf(out, cap, "\x1b]7501;state=%s:kind=%s:app=pic:msg=%s\x1b\\", state, use_kind, b64);
    else if (use_kind)
        n = snprintf(out, cap, "\x1b]7501;state=%s:kind=%s:app=pic\x1b\\", state, use_kind);
    else if (clen > 0)
        n = snprintf(out, cap, "\x1b]7501;state=%s:app=pic:msg=%s\x1b\\", state, b64);
    else
        n = snprintf(out, cap, "\x1b]7501;state=%s:app=pic\x1b\\", state);
    if (n <= 0 || (size_t)n >= cap) {
        if (cap)
            out[0] = '\0';
        return 0;
    }
    return (size_t)n;
}

void tui_keys_free(tui_keys *k)
{
    if (!k)
        return;
    for (size_t i = 0; i < k->q_n; i++)
        free(k->q[k->q_head + i].paste);
    free(k->in);
    free(k->q);
    free(k->paste);
    free(k);
}

/* Appends n bytes to a growable byte buffer; 0 or -1. */
static int bytes_add(char **p, size_t *n, size_t *cap, const char *s, size_t add)
{
    if (*n + add + 1 > *cap) {
        size_t c = *cap ? *cap : 64;
        while (c < *n + add + 1)
            c *= 2;
        char *q = realloc(*p, c);
        if (!q)
            return -1;
        *p = q, *cap = c;
    }
    if (add)
        memcpy(*p + *n, s, add);
    *n += add;
    return 0;
}

static tui_key *term_push(tui_keys *k, tui_key_kind kind)
{
    if (k->q_head + k->q_n == k->q_cap) {
        if (k->q_head > 0) {
            memmove(k->q, k->q + k->q_head, k->q_n * sizeof *k->q);
            k->q_head = 0;
        } else {
            size_t cap = k->q_cap ? k->q_cap * 2 : 16;
            tui_key *q = realloc(k->q, cap * sizeof *q);
            if (!q)
                return NULL;
            k->q = q, k->q_cap = cap;
        }
    }
    tui_key *e = &k->q[k->q_head + k->q_n++];
    memset(e, 0, sizeof *e);
    e->kind = kind;
    return e;
}

/* A key with the name Pi gives it: modifiers (TUI_MOD_*) and the base key. */
static void key(tui_keys *k, tui_key_kind kind, unsigned mods, const char *base)
{
    tui_key *e = term_push(k, kind);
    if (e) {
        e->mods = mods;
        (void)snprintf(e->base, sizeof e->base, "%s", base);
    }
}

void tui_keys_alt_letters(tui_keys *k, const char *letters)
{
    memset(k->alt, 0, sizeof k->alt);
    for (; letters && *letters; letters++)
        if ((unsigned char)*letters < 128)
            k->alt[(unsigned char)*letters >> 3] |= (unsigned char)(1u << ((unsigned char)*letters & 7));
}

static int alt_letter(const tui_keys *k, unsigned char c)
{
    return c < 128 && (k->alt[c >> 3] & (1u << (c & 7)));
}

/* Alt held with the key D (ESC D on the wire, or kitty's CSI code;3u): the key it is, or 0 when
 * pic has no meaning for it. */
static int alt_key(tui_keys *k, unsigned char d)
{
    switch (d) {
    case 'b': key(k, TUI_KEY_WORD_LEFT, TUI_MOD_ALT, "b"); return 1;
    case 'f': key(k, TUI_KEY_WORD_RIGHT, TUI_MOD_ALT, "f"); return 1;
    case 'd': key(k, TUI_KEY_DELETE_WORD_FWD, TUI_MOD_ALT, "d"); return 1;
    case 'y': key(k, TUI_KEY_YANK_POP, TUI_MOD_ALT, "y"); return 1;
    case 0x1d: key(k, TUI_KEY_JUMP_BACK, TUI_MOD_CTRL | TUI_MOD_ALT, "]"); return 1;
    case 0x7f: key(k, TUI_KEY_DELETE_WORD, TUI_MOD_ALT, "backspace"); return 1;
    case '\r': key(k, TUI_KEY_ALT_ENTER, TUI_MOD_ALT, "enter"); return 1;
    default:
        if (alt_letter(k, d)) {
            char base[2] = {(char)d, 0};
            key(k, TUI_KEY_OTHER, TUI_MOD_ALT, base);
            return 1;
        }
        return 0;
    }
}

/* Up to three numeric parameters of a CSI, split on ';' (a ':' sub-parameter
 * and anything after it is ignored). Missing ones are 0. */
static void csi_params(const char *p, size_t n, long v[3])
{
    size_t idx = 0;
    int in_sub = 0;
    v[0] = v[1] = v[2] = 0;
    for (size_t i = 0; i < n; i++) {
        if (p[i] == ';') {
            if (++idx == 3)
                return;
            in_sub = 0;
        } else if (p[i] == ':') {
            in_sub = 1;
        } else if (p[i] >= '0' && p[i] <= '9' && !in_sub && v[idx] < 100000) {
            v[idx] = v[idx] * 10 + (p[i] - '0');
        }
    }
}

/* Modifier parameter m (1 + shift 1, alt 2, ctrl 4, super 8): is alt or ctrl held? */
static int mod_word(long m)
{
    return m > 1 && ((m - 1) & 6) != 0;
}

/* The modifier bits of parameter m. */
static unsigned mods_of(long m)
{
    return m > 1 ? (unsigned)(m - 1) & 15u : 0;
}

/* The base key Pi names a Kitty / modifyOtherKeys code point; "" for one it has no name for. */
static const char *code_base(long code, char buf[2])
{
    switch (code) {
    case 9: return "tab";
    case 13: return "enter";
    case 27: return "escape";
    case 32: return "space";
    case 127: return "backspace";
    default: break;
    }
    if (code >= 'A' && code <= 'Z')
        code += 'a' - 'A';
    if (code > 32 && code < 127) {
        buf[0] = (char)code;
        buf[1] = '\0';
        return buf;
    }
    return "";
}

/* An SGR mouse report: CSI < b ; x ; y M (press, drag, wheel) or m (release).
 * b: low bits the button (3: none), +4 shift, +8 alt, +16 ctrl, +32 motion,
 * +64 wheel (0 up, 1 down, 2 left, 3 right), +128 extra buttons. x and y count from 1. */
static void on_mouse(tui_keys *k, long v[3], char fin)
{
    long b = v[0];
    if (b < 0 || b >= 128)
        return; /* ignore extra buttons (8-11) and out-of-range codes rather than aliasing onto 0-3 */
    if (b & 64) {
        if ((b & 2) || fin == 'm')
            return; /* ignore horizontal wheel (66 left, 67 right) and wheel releases */
    }
    tui_key *e = term_push(k, TUI_KEY_MOUSE);
    if (!e)
        return;
    e->mx = v[1] > 0 ? (int)v[1] - 1 : 0;
    e->my = v[2] > 0 ? (int)v[2] - 1 : 0;
    e->alt = (b & 8) != 0;
    if (b & 64) {
        e->mouse = TUI_MOUSE_WHEEL;
        e->button = (b & 1) ? 1 : -1;
    } else {
        e->button = (int)(b & 3);
        e->mouse = fin == 'm' ? TUI_MOUSE_RELEASE : (b & 32) ? TUI_MOUSE_DRAG : TUI_MOUSE_PRESS;
    }
}

static void on_ctrl(tui_keys *k, unsigned char c);

/* A code-point key (Kitty CSI code;mod u, xterm CSI 27;mod;code ~). With the kitty protocol on (flag 1)
 * Escape, Ctrl+letter and Alt+key all arrive this way; those a terminal sends as bytes without it are
 * turned back into the same keys here. */
static void on_code_key(tui_keys *k, long code, long m)
{
    char buf[2];
    unsigned mods = mods_of(m);
    const char *base = code_base(code, buf);
    int alt = (mods & TUI_MOD_ALT) != 0;
    tui_key_kind kind = TUI_KEY_OTHER;
    if (!*base)
        return;
    if (mods == 0 && code == 27) {
        key(k, TUI_KEY_ESC, 0, "escape");
        return;
    }
    if (mods == TUI_MOD_SHIFT && code == 9) {
        key(k, TUI_KEY_BACKTAB, TUI_MOD_SHIFT, "tab");
        return;
    }
    if (mods == 0 && (code == 9 || code == 127)) {
        key(k, code == 9 ? TUI_KEY_TAB : TUI_KEY_BACKSPACE, 0, code == 9 ? "tab" : "backspace");
        return;
    }
    if (mods == TUI_MOD_CTRL && ((code >= 'a' && code <= 'z') || (code >= 'A' && code <= 'Z') || code == '\\')) {
        on_ctrl(k, (unsigned char)(code == '\\' ? 0x1c : (code & 0x1f))); /* Ctrl+letter: its control byte */
        return;
    }
    if (mods == TUI_MOD_ALT && code != 13 && code < 127 && code > 32 && alt_key(k, (unsigned char)code))
        return;
    if (mods == TUI_MOD_ALT && code == 127 && alt_key(k, 0x7f))
        return;
    if (code == 13)
        kind = mods && alt ? TUI_KEY_ALT_ENTER : mods ? TUI_KEY_NEWLINE : TUI_KEY_ENTER;
    else if ((code == 45 && (m == 5 || m == 6)) || ((code == 95 || code == 47) && m == 5))
        kind = TUI_KEY_UNDO;
    else if ((code == 118 || code == 86) && (m == 5 || mods == TUI_MOD_SUPER))
        kind = TUI_KEY_CTRL_V;
    else if (code == 93 && m == 5)
        kind = TUI_KEY_JUMP;
    else if (code == 93 && m == 7)
        kind = TUI_KEY_JUMP_BACK;
    else if ((code == 112 || code == 80) && m == 6)
        kind = TUI_KEY_CTRL_P_BACK;
    key(k, kind, mods, base);
}

static void on_csi(tui_keys *k, const char *p, size_t n, char fin)
{
    long v[3];
    unsigned mods;
    csi_params(p, n, v);
    if (n > 0 && p[0] == '<') {
        if (fin == 'M' || fin == 'm')
            on_mouse(k, v, fin);
        return;
    }
    if (n > 0 && (p[0] == '?' || p[0] == '>' || p[0] == '=')) {
        /* A reply, never a key: DA1 (?...c), DA2 (>...c), a mode report (?...$y), the kitty flags (?...u),
         * a colour scheme report (?997;...n). DA1 is the probe's last answer. */
        if (p[0] == '?' && fin == 'c') {
            k->rep.da1 = 1;
            if (k->rep.program_status < 0)
                k->rep.program_status = 0;
            k->rep.seq++;
            k->expect = 0;
        } else if (p[0] == '?' && fin == 'y' && v[0] == 1007) { /* DECRPM: 1 set, 2 reset, 3 and 4 permanently */
            k->rep.alt_scroll = v[1] == 1 || v[1] == 3 ? 1 : v[1] == 2 || v[1] == 4 ? 0 : -1;
            k->rep.seq++;
        } else if (p[0] == '?' && fin == 'y' && v[0] == 2027) { /* grapheme clustering: 1 set, 2 reset, 3 always on; 0 and 4 no */
            k->rep.cluster = v[1] >= 1 && v[1] <= 3 ? (int)v[1] : 0;
            k->rep.seq++;
        } else if (p[0] == '?' && fin == 'u') { /* the kitty keyboard flags in force: the terminal speaks the protocol */
            k->rep.kitty = (int)v[0];
            k->rep.seq++;
        }
        return;
    }
    if (n == 0 && (fin == 'I' || fin == 'O')) { /* focus in, focus out (DECSET 1004) */
        k->rep.focus = fin == 'I';
        k->rep.focus_in += fin == 'I';
        k->rep.seq++;
        return;
    }
    mods = mods_of(v[1]);
    switch (fin) {
    case 'A': key(k, v[1] == 3 ? TUI_KEY_ALT_UP : TUI_KEY_UP, mods, "up"); break;
    case 'B': key(k, TUI_KEY_DOWN, mods, "down"); break;
    case 'C': key(k, mod_word(v[1]) ? TUI_KEY_WORD_RIGHT : TUI_KEY_RIGHT, mods, "right"); break;
    case 'D': key(k, mod_word(v[1]) ? TUI_KEY_WORD_LEFT : TUI_KEY_LEFT, mods, "left"); break;
    case 'H': key(k, v[1] == 5 ? TUI_KEY_CTRL_HOME : TUI_KEY_HOME, mods, "home"); break;
    case 'F': key(k, v[1] == 5 ? TUI_KEY_CTRL_END : TUI_KEY_END, mods, "end"); break;
    case 'Z': key(k, TUI_KEY_BACKTAB, TUI_MOD_SHIFT, "tab"); break;
    case '~':
        switch (v[0]) {
        case 1: case 7: key(k, TUI_KEY_HOME, mods, "home"); break;
        case 2: key(k, TUI_KEY_OTHER, mods, "insert"); break;
        case 4: case 8: key(k, TUI_KEY_END, mods, "end"); break;
        case 3: key(k, v[1] == 3 ? TUI_KEY_DELETE_WORD_FWD : TUI_KEY_DELETE, mods, "delete"); break;
        case 5: key(k, TUI_KEY_PAGEUP, mods, "pageUp"); break;
        case 6: key(k, TUI_KEY_PAGEDOWN, mods, "pageDown"); break;
        case 11: case 12: case 13: case 14: case 15: {
            char f[4] = {'f', (char)('0' + (v[0] - 10)), 0, 0};
            key(k, TUI_KEY_OTHER, mods, f);
            break;
        }
        case 17: case 18: case 19: case 20: case 21: {
            char f[4] = {'f', (char)('0' + (v[0] - 11)), 0, 0};
            key(k, TUI_KEY_OTHER, mods, f);
            break;
        }
        case 23: key(k, TUI_KEY_OTHER, mods, "f11"); break;
        case 24: key(k, TUI_KEY_OTHER, mods, "f12"); break;
        case 200: k->in_paste = 1, k->paste_n = 0; break;
        case 27: on_code_key(k, v[2], v[1]); break; /* xterm modifyOtherKeys: CSI 27 ; mod ; code ~ */
        default: break; /* includes a stray 201~ */
        }
        break;
    case 'u': on_code_key(k, v[0], v[1]); break; /* kitty: CSI code ; mod u */
    default: break; /* unknown: dropped */
    }
}

/* Length of a UTF-8 sequence from its lead byte; 0 for a non-lead byte. */
static size_t utf8_need(unsigned char c)
{
    if (c >= 0xC2 && c <= 0xDF) return 2;
    if (c >= 0xE0 && c <= 0xEF) return 3;
    if (c >= 0xF0 && c <= 0xF4) return 4;
    return 0;
}

static void on_ctrl(tui_keys *k, unsigned char c)
{
    char name[2] = {(char)('a' + c - 1), 0};
    tui_key_kind kind = TUI_KEY_OTHER;
    switch (c) {
    case 0x08: case 0x7f: key(k, TUI_KEY_BACKSPACE, 0, "backspace"); return;
    case 0x09: key(k, TUI_KEY_TAB, 0, "tab"); return;
    case 0x0d: key(k, TUI_KEY_ENTER, 0, "enter"); return;
    case 0x1c: key(k, TUI_KEY_OTHER, TUI_MOD_CTRL, "\\"); return;
    case 0x1d: key(k, TUI_KEY_JUMP, TUI_MOD_CTRL, "]"); return;
    case 0x1f: key(k, TUI_KEY_UNDO, TUI_MOD_CTRL, "-"); return;
    case 0x01: kind = TUI_KEY_HOME; break;
    case 0x02: kind = TUI_KEY_LEFT; break;
    case 0x03: kind = TUI_KEY_CTRL_C; break;
    case 0x04: kind = TUI_KEY_CTRL_D; break;
    case 0x05: kind = TUI_KEY_END; break;
    case 0x06: kind = TUI_KEY_RIGHT; break;
    case 0x07: kind = TUI_KEY_CTRL_G; break;
    case 0x0a: kind = TUI_KEY_NEWLINE; break;
    case 0x0b: kind = TUI_KEY_KILL_LINE; break;
    case 0x0c: kind = TUI_KEY_CTRL_L; break;
    case 0x0f: kind = TUI_KEY_CTRL_O; break;
    case 0x10: kind = TUI_KEY_CTRL_P; break;
    case 0x13: kind = TUI_KEY_CTRL_S; break;
    case 0x14: kind = TUI_KEY_CTRL_T; break;
    case 0x15: kind = TUI_KEY_KILL_START; break;
    case 0x16: kind = TUI_KEY_CTRL_V; break;
    case 0x17: kind = TUI_KEY_DELETE_WORD; break;
    case 0x18: kind = TUI_KEY_CTRL_X; break;
    case 0x19: kind = TUI_KEY_YANK; break;
    case 0x1a: kind = TUI_KEY_CTRL_Z; break;
    default: if (c < 1 || c > 26) return; break;
    }
    key(k, kind, TUI_MOD_CTRL, name);
}

/* Finishes a bracketed paste: CRLF and CR become LF. */
static void paste_done(tui_keys *k)
{
    /* Always leave paste mode, even when the paste has to be dropped. */
    k->in_paste = 0;
    size_t len = k->paste_n;
    k->paste_n = 0;
    char *out = malloc(len + 1);
    if (!out)
        return;
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        if (k->paste[i] == '\r') {
            out[o++] = '\n';
            if (i + 1 < len && k->paste[i + 1] == '\n')
                i++;
        } else {
            out[o++] = k->paste[i];
        }
    }
    out[o] = 0;
    tui_key *e = term_push(k, TUI_KEY_PASTE);
    if (!e) {
        free(out);
        return;
    }
    e->paste = out;
    e->paste_len = o;
}

/* Decodes what it can from k->in; leaves an incomplete tail at the front. */
static void decode(tui_keys *k)
{
    size_t pos = 0, n = k->in_n;
    const char *in = k->in;
    while (pos < n) {
        if (k->in_paste) {
            const char *end = NULL;
            for (size_t i = pos; i + PASTE_END_LEN <= n; i++) {
                if (memcmp(in + i, PASTE_END, PASTE_END_LEN) == 0) {
                    end = in + i;
                    break;
                }
            }
            if (end) {
                size_t take = (size_t)(end - (in + pos));
                (void)bytes_add(&k->paste, &k->paste_n, &k->paste_cap, in + pos, take);
                pos += take + PASTE_END_LEN;
                paste_done(k);
                continue;
            }
            /* Keep a possible partial terminator (up to 5 bytes) for later. */
            size_t keep = n - pos < PASTE_END_LEN - 1 ? n - pos : PASTE_END_LEN - 1;
            size_t take = n - pos - keep;
            (void)bytes_add(&k->paste, &k->paste_n, &k->paste_cap, in + pos, take);
            pos += take;
            break;
        }
        unsigned char c = (unsigned char)in[pos];
        if (c == 0x1b) {
            if (pos + 1 == n)
                break; /* lone ESC for now */
            unsigned char d = (unsigned char)in[pos + 1];
            if (k->expect && (d == ']' || d == 'P' || d == '_' || d == '^' || d == 'X')) {
                /* A string reply: up to BEL (OSC only) or ESC \. An ESC that starts anything else means
                 * the reply was cut off: what came of it is dropped and decoding resumes there. */
                size_t i = pos + 2, end = 0, body = 0;
                int cut = 0;
                for (; i < n; i++) {
                    if (in[i] == 0x07 && d == ']') {
                        body = i, end = i + 1;
                        break;
                    }
                    if (in[i] == 0x1b) {
                        if (i + 1 < n && in[i + 1] == '\\')
                            body = i, end = i + 2;
                        else if (i + 1 < n)
                            cut = 1, end = i;
                        break;
                    }
                }
                if (!end) {
                    if (n - pos > REPLY_MAX)
                        pos = n; /* never terminated: dropped */
                    break;
                }
                if (!cut && d == ']')
                    on_osc(k, in + pos + 2, body - pos - 2);
                pos = end;
            } else if (d == '[') {
                size_t i = pos + 2;
                while (i < n && !((unsigned char)in[i] >= 0x40 && (unsigned char)in[i] <= 0x7E))
                    i++;
                if (i == n)
                    break; /* unfinished CSI */
                on_csi(k, in + pos + 2, i - pos - 2, in[i]);
                pos = i + 1;
            } else if (d == 'O') {
                if (pos + 2 >= n)
                    break;
                switch (in[pos + 2]) {
                case 'A': key(k, TUI_KEY_UP, 0, "up"); break;
                case 'B': key(k, TUI_KEY_DOWN, 0, "down"); break;
                case 'C': key(k, TUI_KEY_RIGHT, 0, "right"); break;
                case 'D': key(k, TUI_KEY_LEFT, 0, "left"); break;
                case 'H': key(k, TUI_KEY_HOME, 0, "home"); break;
                case 'F': key(k, TUI_KEY_END, 0, "end"); break;
                case 'P': key(k, TUI_KEY_OTHER, 0, "f1"); break;
                case 'Q': key(k, TUI_KEY_OTHER, 0, "f2"); break;
                case 'R': key(k, TUI_KEY_OTHER, 0, "f3"); break;
                case 'S': key(k, TUI_KEY_OTHER, 0, "f4"); break;
                default: break;
                }
                pos += 3;
            } else if (d == 0x1b) {
                key(k, TUI_KEY_ESC, 0, "escape"); /* ESC ESC: the first one is a lone Escape */
                pos++;
            } else {
                /* Alt+key. Any other key after ESC is a lone Escape and then
                 * that key: on a slow link, or a busy machine, Escape and what
                 * is typed next arrive in one read, and dropping them as an
                 * unknown Alt+key loses both. */
                if (alt_key(k, d)) {
                    pos += 2;
                } else {
                    key(k, TUI_KEY_ESC, 0, "escape");
                    pos += 1;
                }
            }
        } else if (c < 0x20 || c == 0x7f) {
            on_ctrl(k, c);
            pos++;
        } else if (c < 0x80) {
            tui_key *e = term_push(k, TUI_KEY_CHAR);
            if (e)
                e->text[0] = (char)c;
            pos++;
        } else {
            size_t need = utf8_need(c);
            if (need == 0) {
                pos++; /* stray continuation or invalid byte */
            } else if (pos + need > n) {
                break; /* incomplete character */
            } else {
                uint32_t cp;
                size_t used = tui_utf8_decode(in + pos, need, &cp);
                if (used == need) {
                    tui_key *e = term_push(k, TUI_KEY_CHAR);
                    if (e)
                        memcpy(e->text, in + pos, need);
                }
                pos += used;
            }
        }
    }
    memmove(k->in, k->in + pos, n - pos);
    k->in_n = n - pos;
}

void tui_keys_feed(tui_keys *k, const char *buf, size_t n)
{
    k->stale = 0;
    if (bytes_add(&k->in, &k->in_n, &k->in_cap, buf, n) == 0)
        decode(k);
}

int tui_keys_next(tui_keys *k, tui_key *out)
{
    if (k->q_n == 0)
        return 0;
    *out = k->q[k->q_head++];
    k->q_n--;
    return 1;
}

int tui_keys_waiting(const tui_keys *k)
{
    return !k->in_paste && k->in_n > 0;
}

int tui_keys_queued(const tui_keys *k)
{
    return k->q_n > 0;
}

void tui_keys_flush(tui_keys *k)
{
    if (k->in_paste)
        return; /* the paste end is still to come */
    if (k->in_n == 1 && k->in[0] == 0x1b) {
        if (k->expect && ++k->stale < 3)
            return; /* it may open a reply whose rest is still on its way */
        key(k, TUI_KEY_ESC, 0, "escape");
        k->in_n = 0;
        k->stale = 0;
    } else if (k->in_n > 0 && !k->expect && ++k->stale >= 3) {
        k->in_n = 0; /* an unfinished sequence that never completed */
        k->stale = 0;
    }
}

/* ---- raw mode ---------------------------------------------------------- */

static struct termios saved_termios;
static volatile sig_atomic_t saved_fd = -1;
static volatile sig_atomic_t alt_fd = -1; /* fullscreen is on, on this fd */

#define ALT_ON "\x1b[?1049h\x1b[?7l\x1b[2J\x1b[H"
#define MOUSE_ON "\x1b[?1000h\x1b[?1002h\x1b[?1006h"
/* Tracking off, and the terminal's alternate scroll mode with it: without tracking it would turn the wheel
 * into Up and Down, which walk the prompt history. */
#define MOUSE_OFF "\x1b[?1006l\x1b[?1002l\x1b[?1000l\x1b[?1007l"
/* Ends a synchronized update a crash may have left open, too. */
#define ALT_OFF "\x1b[?2026l\x1b[?1006l\x1b[?1002l\x1b[?1000l\x1b[?7h\x1b[?1049l\x1b[?25h"
#define ALT_SCROLL_BACK "\x1b[?1007h"

static volatile sig_atomic_t mouse_want = 1;   /* tracking while fullscreen */
static volatile sig_atomic_t alt_scroll_on;    /* the terminal reported alternate scroll on */
static volatile sig_atomic_t alt_scroll_off;   /* pic turned it off since entering */
static volatile sig_atomic_t progress_active;  /* OSC 9;4 progress was started on stdout */
static volatile sig_atomic_t prog_status_active; /* OSC 7501 status was reported on stdout */
static char last_prog_status[384];

static void term_write(int fd, const char *s, size_t n)
{
    if (write(fd, s, n) < 0) {
        /* the next frame is drawn anyway */
    }
}

void tui_term_progress_write(int fd, int active)
{
    char buf[32];
    int want = active != 0;
    size_t n;
    if (fd < 0 || !isatty(fd) || want == progress_active)
        return;
    n = tui_term_progress(buf, sizeof buf, want);
    if (n) {
        term_write(fd, buf, n);
        progress_active = want;
    }
}

void tui_term_program_status_write(int fd, const char *state, const char *kind, const char *msg)
{
    const char *term = getenv("TERM");
    char buf[384];
    size_t n;
    if (fd < 0 || !isatty(fd) || (term && strcmp(term, "dumb") == 0))
        return;
    n = tui_term_program_status(buf, sizeof buf, state, kind, msg);
    if (!n)
        return;
    if (!prog_status_active)
        last_prog_status[0] = '\0';
    if (strcmp(buf, last_prog_status) == 0)
        return;
    term_write(fd, buf, n);
    (void)snprintf(last_prog_status, sizeof last_prog_status, "%s", buf);
    prog_status_active = strcmp(state, "clear") != 0;
}

static void mouse_write(int fd, int on)
{
    static const char seq_on[] = MOUSE_ON, seq_off[] = MOUSE_OFF;
    if (on) {
        term_write(fd, seq_on, sizeof seq_on - 1);
    } else {
        term_write(fd, seq_off, sizeof seq_off - 1);
        alt_scroll_off = 1;
    }
}

void tui_term_alt(int fd, int on)
{
    static const char seq_on[] = ALT_ON, seq_off[] = ALT_OFF, back[] = ALT_SCROLL_BACK;
    if (on && alt_fd < 0) {
        term_write(fd, seq_on, sizeof seq_on - 1);
        mouse_write(fd, mouse_want);
        alt_fd = fd;
    } else if (!on && alt_fd >= 0) {
        alt_fd = -1;
        if (alt_scroll_off && alt_scroll_on)
            term_write(fd, back, sizeof back - 1);
        alt_scroll_off = 0;
        term_write(fd, seq_off, sizeof seq_off - 1);
    }
}

void tui_term_mouse(int on)
{
    on = on != 0;
    if (on == mouse_want)
        return;
    mouse_want = on;
    if (alt_fd >= 0)
        mouse_write(alt_fd, on);
}

int tui_term_mouse_wanted(void)
{
    return mouse_want;
}

void tui_term_alt_scroll_was(int on)
{
    alt_scroll_on = on == 1;
}

char *tui_term_osc52(const char *t, size_t n, int tmux, size_t *len)
{
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t cap = 4 * ((n + 2) / 3) + 32, o = 0;
    char *out;
    *len = 0;
    if (n > TUI_OSC52_MAX || !(out = malloc(cap)))
        return NULL;
    if (tmux) {
        memcpy(out, "\x1bPtmux;\x1b", 8); /* tmux passes it on with each ESC doubled */
        o = 8;
    }
    memcpy(out + o, "\x1b]52;c;", 7);
    o += 7;
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = (unsigned)(unsigned char)t[i] << 16 | (i + 1 < n ? (unsigned)(unsigned char)t[i + 1] << 8 : 0) |
                     (i + 2 < n ? (unsigned char)t[i + 2] : 0);
        out[o++] = b64[v >> 18 & 63];
        out[o++] = b64[v >> 12 & 63];
        out[o++] = i + 1 < n ? b64[v >> 6 & 63] : '=';
        out[o++] = i + 2 < n ? b64[v & 63] : '=';
    }
    out[o++] = '\a';
    if (tmux) {
        out[o++] = 0x1b;
        out[o++] = '\\';
    }
    out[o] = '\0';
    *len = o;
    return out;
}

/* The modes the probe found the terminal to have, written on entering raw mode and taken back on leaving it
 * (async-signal-safe: a crash restores them too). */
static volatile sig_atomic_t kitty_want;     /* push the keyboard flags while raw */
static volatile sig_atomic_t cluster_set;    /* mode 2027 was off and pic turned it on */

static void mode_write(int fd, int on)
{
    static const char kitty_on[] = "\x1b[>1u", kitty_off[] = "\x1b[<u", cl_on[] = "\x1b[?2027h", cl_off[] = "\x1b[?2027l";
    if (kitty_want)
        term_write(fd, on ? kitty_on : kitty_off, on ? sizeof kitty_on - 1 : sizeof kitty_off - 1);
    if (cluster_set)
        term_write(fd, on ? cl_on : cl_off, sizeof cl_on - 1);
}

void tui_term_clusters(int state)
{
    int fd = saved_fd;
    tui_width_clusters(state >= 1 && state <= 3);
    if (state == 2 && !cluster_set) {
        cluster_set = 1;
        if (fd >= 0)
            term_write(fd, "\x1b[?2027h", 8);
    }
}

void tui_term_kitty(int answered)
{
    int fd = saved_fd;
    if (answered && !kitty_want) {
        kitty_want = 1;
        if (fd >= 0)
            term_write(fd, "\x1b[>1u", 5);
    }
}

int tui_term_raw(int fd)
{
    struct termios t;
    if (tcgetattr(fd, &t) != 0)
        return -1;
    if (saved_fd < 0) {
        saved_termios = t;
        saved_fd = fd;
    }
    t.c_iflag &= (tcflag_t) ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON | IXOFF);
    /* Output processing stays on so "\n" still returns the carriage. */
    t.c_lflag &= (tcflag_t) ~(ECHO | ICANON | IEXTEN | ISIG);
    t.c_cflag |= CS8;
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    if (tcsetattr(fd, TCSADRAIN, &t) != 0)
        return -1;
    static const char on[] = "\x1b[?2004h\x1b[?1004h";
    if (write(fd, on, sizeof on - 1) < 0)
        return 0; /* raw mode is on; bracketed paste is optional */
    mode_write(fd, 1);
    return 0;
}

void tui_term_restore(void)
{
    if (prog_status_active) {
        prog_status_active = 0;
        term_write(STDOUT_FILENO, "\x1b]7501;state=clear\x1b\\", 20);
    }
    if (progress_active) {
        progress_active = 0;
        term_write(STDOUT_FILENO, "\x1b]9;4;0\x07", 8);
    }
    if (alt_fd >= 0)
        tui_term_alt(alt_fd, 0);
    int fd = saved_fd;
    if (fd < 0)
        return;
    saved_fd = -1;
    static const char off[] = "\x1b[?1004l\x1b[?2004l";
    mode_write(fd, 0);
    if (write(fd, off, sizeof off - 1) < 0) {
        /* nothing to do: restoring the mode below matters more */
    }
    (void)tcsetattr(fd, TCSADRAIN, &saved_termios);
}

void tui_term_size(int fd, int *cols, int *rows)
{
    struct winsize ws;
    if (ioctl(fd, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
        *cols = ws.ws_col;
        *rows = ws.ws_row;
    } else {
        *cols = 80;
        *rows = 24;
    }
}
