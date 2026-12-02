/* UTF-8 measurement and wrapping; see width.h. */
#include "tui/width.h"

#include <stdlib.h>
#include <string.h>

#define ESC "\x1b"

size_t tui_utf8_decode(const char *s, size_t len, uint32_t *cp)
{
    const unsigned char *p = (const unsigned char *)s;
    uint32_t c = p[0];
    size_t need;
    uint32_t min;
    if (c < 0x80) {
        *cp = c;
        return 1;
    }
    if (c >= 0xC2 && c <= 0xDF) {
        need = 2, min = 0x80, c &= 0x1F;
    } else if (c >= 0xE0 && c <= 0xEF) {
        need = 3, min = 0x800, c &= 0x0F;
    } else if (c >= 0xF0 && c <= 0xF4) {
        need = 4, min = 0x10000, c &= 0x07;
    } else {
        goto bad;
    }
    if (len < need)
        goto bad;
    for (size_t i = 1; i < need; i++) {
        if ((p[i] & 0xC0) != 0x80)
            goto bad;
        c = (c << 6) | (p[i] & 0x3F);
    }
    if (c < min || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF))
        goto bad;
    *cp = c;
    return need;
bad:
    *cp = 0xFFFD;
    return 1;
}

typedef struct {
    uint32_t lo, hi;
} range;

/* Sorted, non-overlapping. Zero width: combining marks, ZWSP..RLM (incl.
 * ZWJ), variation selectors, line/paragraph separators, BOM. */
static const range zero_ranges[] = {
    {0x0300, 0x036F}, {0x0483, 0x0489}, {0x0591, 0x05BD}, {0x0610, 0x061A},
    {0x064B, 0x065F}, {0x1AB0, 0x1AFF}, {0x1DC0, 0x1DFF}, {0x200B, 0x200F},
    {0x2028, 0x202E}, {0x2060, 0x2064}, {0x20D0, 0x20FF}, {0xFE00, 0xFE0F},
    {0xFE20, 0xFE2F}, {0xFEFF, 0xFEFF}, {0xE0100, 0xE01EF},
};

/* Width 2: East Asian wide/fullwidth and emoji presentation blocks. The
 * U+2600..27BF dingbat/symbol block is mostly text-presentation (width 1 in
 * wcwidth), so only the common emoji-presentation members are listed. */
static const range wide_ranges[] = {
    {0x1100, 0x115F}, {0x231A, 0x231B}, {0x23E9, 0x23EC}, {0x23F0, 0x23F0},
    {0x23F3, 0x23F3}, {0x25FD, 0x25FE}, {0x2614, 0x2615}, {0x2648, 0x2653},
    {0x267F, 0x267F}, {0x2693, 0x2693}, {0x26A1, 0x26A1}, {0x26AA, 0x26AB},
    {0x26BD, 0x26BE}, {0x26C4, 0x26C5}, {0x26CE, 0x26CE}, {0x26D4, 0x26D4},
    {0x26EA, 0x26EA}, {0x26F2, 0x26F3}, {0x26F5, 0x26F5}, {0x26FA, 0x26FA},
    {0x26FD, 0x26FD}, {0x2705, 0x2705}, {0x270A, 0x270B}, {0x2728, 0x2728},
    {0x274C, 0x274C}, {0x274E, 0x274E}, {0x2753, 0x2755}, {0x2757, 0x2757},
    {0x2795, 0x2797}, {0x27B0, 0x27B0}, {0x27BF, 0x27BF}, {0x2B1B, 0x2B1C},
    {0x2B50, 0x2B50}, {0x2B55, 0x2B55}, {0x2E80, 0x303E}, {0x3041, 0xA4CF},
    {0xAC00, 0xD7A3}, {0xF900, 0xFAFF}, {0xFE30, 0xFE4F}, {0xFF00, 0xFF60},
    {0xFFE0, 0xFFE6}, {0x1F300, 0x1F64F}, {0x1F680, 0x1F6FF},
    {0x1F900, 0x1F9FF}, {0x1FA70, 0x1FAFF}, {0x20000, 0x3FFFD},
};

static int in_ranges(const range *t, size_t n, uint32_t cp)
{
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (cp < t[mid].lo)
            hi = mid;
        else if (cp > t[mid].hi)
            lo = mid + 1;
        else
            return 1;
    }
    return 0;
}

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

int tui_cp_width(uint32_t cp)
{
    if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0))
        return 0;
    if (cp < 0x300)
        return 1;
    if (in_ranges(zero_ranges, COUNT(zero_ranges), cp))
        return 0;
    if (in_ranges(wide_ranges, COUNT(wide_ranges), cp))
        return 2;
    return 1;
}


/* ---- grapheme clusters (mode 2027) ------------------------------------------------------------
 * When the terminal clusters (it reported DECRQM 2027 and pic set it), a ZWJ sequence, an emoji with
 * a skin tone or VS16, a keycap and a flag are one two-column cell, and a combining mark joins the
 * character before it. Off, every code point is measured alone, as terminals that do not cluster do. */
static int clusters_on;

void tui_width_clusters(int on)
{
    clusters_on = on != 0;
}

int tui_width_clusters_on(void)
{
    return clusters_on;
}

static int is_pict(uint32_t cp)
{
    return (cp >= 0x1F000 && cp <= 0x1FAFF) || (cp >= 0x2190 && cp <= 0x2BFF) || cp == 0xA9 || cp == 0xAE ||
           cp == 0x203C || cp == 0x2049 || cp == 0x2122 || cp == 0x2139 || cp == 0x3030 || cp == 0x303D ||
           cp == 0x3297 || cp == 0x3299;
}

/* Marks that stay in the cluster of the character before them: combining marks, variation selectors,
 * the combining keycap, skin tones, emoji tags. */
static int is_extend(uint32_t cp)
{
    return (cp >= 0x300 && cp <= 0x36F) || (cp >= 0x1AB0 && cp <= 0x1AFF) || (cp >= 0x1DC0 && cp <= 0x1DFF) ||
           (cp >= 0x20D0 && cp <= 0x20FF) || (cp >= 0xFE00 && cp <= 0xFE0F) || (cp >= 0xFE20 && cp <= 0xFE2F) ||
           (cp >= 0x1F3FB && cp <= 0x1F3FF) || (cp >= 0xE0020 && cp <= 0xE007F) || (cp >= 0xE0100 && cp <= 0xE01EF);
}

size_t tui_cluster_at(const char *s, size_t len, int *cols)
{
    uint32_t c0, c, last;
    size_t n = tui_utf8_decode(s, len, &c0), used = n;
    int w = tui_cp_width(c0), emoji = 0, pictbase = 0, ri = c0 >= 0x1F1E6 && c0 <= 0x1F1FF;
    if (!clusters_on || n >= len || (unsigned char)s[n] < 0xCC || c0 < 0x20) {
        *cols = w;
        return n;
    }
    last = c0;
    pictbase = w == 2 || is_pict(c0);
    while (used < len) {
        size_t m = tui_utf8_decode(s + used, len - used, &c);
        if (c == 0x200D) { /* ZWJ: joins the next pictograph to this one */
            uint32_t nx;
            size_t k;
            if (!is_pict(last) || used + m >= len)
                break;
            k = tui_utf8_decode(s + used + m, len - used - m, &nx);
            if (!is_pict(nx))
                break;
            used += m + k;
            last = nx;
            emoji = 1;
        } else if (is_extend(c) || c == 0x20E3) {
            /* Only an emoji base widens: a letter keeps its width under VS16 or a skin tone. */
            if (c == 0x20E3 || c == 0xFE0F)
                emoji |= pictbase || (c0 >= '0' && c0 <= '9') || c0 == '#' || c0 == '*';
            else if (c >= 0x1F3FB && c <= 0x1F3FF)
                emoji |= pictbase;
            used += m;
        } else if (ri && c >= 0x1F1E6 && c <= 0x1F1FF && used == n) { /* a flag: two regional indicators */
            used += m;
            emoji = 1;
        } else {
            break;
        }
    }
    *cols = emoji ? 2 : w;
    return used;
}

/* Bytes of the escape sequence at s[0] == ESC. CSI ends at a final byte
 * 0x40..0x7E, OSC at BEL or ESC \, APC/DCS/PM/SOS at ESC \; any other ESC x
 * is two bytes. A truncated sequence takes the rest of the text. */
static size_t wd_esc_len(const char *s, size_t len)
{
    if (len < 2)
        return len;
    if (s[1] == '[') {
        for (size_t i = 2; i < len; i++) {
            unsigned char c = (unsigned char)s[i];
            if (c >= 0x40 && c <= 0x7E)
                return i + 1;
        }
        return len;
    }
    if (s[1] == ']') {
        for (size_t i = 2; i < len; i++) {
            if (s[i] == '\a')
                return i + 1;
            if (s[i] == 0x1b && i + 1 < len && s[i + 1] == '\\')
                return i + 2;
        }
        return len;
    }
    if (s[1] == '_' || s[1] == 'P' || s[1] == '^' || s[1] == 'X') {
        for (size_t i = 2; i < len; i++) {
            if (s[i] == 0x1b && i + 1 < len && s[i + 1] == '\\')
                return i + 2;
        }
        return len;
    }
    return 2;
}

size_t tui_width(const char *s, size_t len)
{
    size_t w = 0, i = 0;
    while (i < len) {
        if (s[i] == 0x1b) {
            i += wd_esc_len(s + i, len - i);
        } else if (s[i] == '\t') {
            w += 4, i++;
        } else {
            int cw;
            i += tui_cluster_at(s + i, len - i, &cw);
            w += (size_t)cw;
        }
    }
    return w;
}

size_t tui_fit(const char *s, size_t len, size_t cols)
{
    size_t w = 0, i = 0;
    while (i < len) {
        size_t n, cw;
        if (s[i] == '\n')
            break;
        if (s[i] == 0x1b) {
            n = wd_esc_len(s + i, len - i), cw = 0;
        } else if (s[i] == '\t') {
            n = 1, cw = 4;
        } else {
            int c;
            n = tui_cluster_at(s + i, len - i, &c);
            cw = (size_t)c;
        }
        if (w + cw > cols)
            break;
        w += cw, i += n;
    }
    return i;
}

int tui_lines_add(tui_lines *l, const char *s, size_t len)
{
    if (l->n == l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 8;
        char **p = realloc(l->lines, cap * sizeof *p);
        if (!p)
            return -1;
        l->lines = p, l->cap = cap;
    }
    char *c = malloc(len + 1);
    if (!c)
        return -1;
    memcpy(c, s, len);
    c[len] = 0;
    l->lines[l->n++] = c;
    return 0;
}

void tui_lines_clear(tui_lines *l)
{
    for (size_t i = 0; i < l->n; i++)
        free(l->lines[i]);
    free(l->lines);
    l->lines = NULL;
    l->n = l->cap = 0;
}

/* ---- wrapping ---------------------------------------------------------- */

typedef struct {
    char *p;
    size_t n, cap;
} wd_buf;

static int buf_add(wd_buf *b, const char *s, size_t n)
{
    if (b->n + n > b->cap) {
        size_t cap = b->cap ? b->cap : 64;
        while (cap < b->n + n)
            cap *= 2;
        char *p = realloc(b->p, cap);
        if (!p)
            return -1;
        b->p = p, b->cap = cap;
    }
    if (n)
        memcpy(b->p + b->n, s, n);
    b->n += n;
    return 0;
}

#define SGR_MAX 512

/* The line being built. brk is the byte offset in cur where the last run of
 * spaces starts (-1: none; leading indentation is not a break point) and
 * sgr_brk the style active there. prev_space: the last visible character was
 * a space (escapes do not interrupt a run). */
typedef struct {
    tui_lines *out;
    size_t cols;
    wd_buf cur, sgr, sgr_brk;
    wd_buf link, link_brk; /* the open OSC 8 hyperlink: its opening sequence */
    size_t curw;
    long brk;
    int prev_space, has_text;
    int dropping; /* just broke a line: spaces up to the next word are dropped */
} wrap;

static int wd_emit(wrap *w, const char *s, size_t n, const wd_buf *style, const wd_buf *link)
{
    wd_buf line = {0};
    int rc = buf_add(&line, s, n);
    if (rc == 0 && style->n)
        rc = buf_add(&line, ESC "[0m", 4);
    if (rc == 0 && link->n)
        rc = buf_add(&line, ESC "]8;;" ESC "\\", 7);
    if (rc == 0)
        rc = tui_lines_add(w->out, line.p ? line.p : "", line.n);
    free(line.p);
    return rc;
}

/* Ends the current line at byte pos (everything after it moves to the next
 * line, minus the spaces at its front); style is the SGR state at pos. */
static int break_at(wrap *w, size_t pos, wd_buf style)
{
    const wd_buf *link = pos == w->cur.n ? &w->link : &w->link_brk;
    wd_buf rest = {0};
    size_t i = pos;
    int skipping = 1, rc = 0;
    while (i < w->cur.n && rc == 0) {
        if (w->cur.p[i] == 0x1b) {
            size_t n = wd_esc_len(w->cur.p + i, w->cur.n - i);
            rc = buf_add(&rest, w->cur.p + i, n);
            i += n;
        } else if (skipping && w->cur.p[i] == ' ') {
            i++;
        } else {
            skipping = 0;
            rc = buf_add(&rest, w->cur.p + i, 1);
            i++;
        }
    }
    if (rc == 0)
        rc = wd_emit(w, w->cur.p, pos, &style, link);
    if (rc == 0) {
        w->cur.n = 0;
        rc = buf_add(&w->cur, style.p, style.n);
        if (rc == 0)
            rc = buf_add(&w->cur, link->p, link->n);
        if (rc == 0)
            rc = buf_add(&w->cur, rest.p, rest.n);
        w->curw = tui_width(rest.p ? rest.p : "", rest.n);
    }
    free(rest.p);
    w->brk = -1;
    w->prev_space = 0;
    w->has_text = w->curw > 0;
    w->dropping = 1;
    return rc;
}

static int sgr_update(wrap *w, const char *e, size_t n)
{
    /* e is ESC [ params m */
    if (n == 3 || (n == 4 && e[2] == '0')) {
        w->sgr.n = 0;
        return 0;
    }
    if (w->sgr.n + n > SGR_MAX)
        return 0;
    return buf_add(&w->sgr, e, n);
}

static int add_space(wrap *w)
{
    if (w->dropping)
        return 0;
    if (w->curw + 1 > w->cols) {
        /* The space would hang past the edge: break here, dropping it. */
        if (w->prev_space && w->brk >= 0)
            return break_at(w, (size_t)w->brk, w->sgr_brk);
        return break_at(w, w->cur.n, w->sgr);
    }
    if (!w->prev_space && w->has_text) {
        w->brk = (long)w->cur.n;
        w->sgr_brk.n = 0;
        w->link_brk.n = 0;
        if (buf_add(&w->sgr_brk, w->sgr.p, w->sgr.n) || buf_add(&w->link_brk, w->link.p, w->link.n))
            return -1;
    }
    w->prev_space = w->has_text;
    w->curw++;
    return buf_add(&w->cur, " ", 1);
}

static int add_char(wrap *w, const char *s, size_t n, size_t cw)
{
    while (w->curw > 0 && w->curw + cw > w->cols) {
        int rc = w->brk >= 0 ? break_at(w, (size_t)w->brk, w->sgr_brk) : break_at(w, w->cur.n, w->sgr);
        if (rc)
            return rc;
    }
    w->prev_space = 0;
    w->has_text = 1;
    w->dropping = 0;
    w->curw += cw;
    return buf_add(&w->cur, s, n);
}

int tui_wrap(const char *text, size_t len, size_t cols, tui_lines *out)
{
    wrap w = {.out = out, .cols = cols ? cols : 1, .brk = -1};
    size_t i = 0;
    int rc = 0;
    while (i < len && rc == 0) {
        unsigned char c = (unsigned char)text[i];
        if (c == 0x1b) {
            /* Only SGR (ESC [ params m) is kept; any other escape is dropped. */
            size_t n = wd_esc_len(text + i, len - i);
            if (n >= 3 && text[i + 1] == '[' && text[i + n - 1] == 'm') {
                rc = sgr_update(&w, text + i, n);
                if (rc == 0)
                    rc = buf_add(&w.cur, text + i, n);
            } else if (n >= 5 && text[i + 1] == ']' && memcmp(text + i + 2, "8;", 2) == 0) {
                /* OSC 8 hyperlink: kept; an empty destination closes it. */
                const char *semi = memchr(text + i + 4, ';', n - 4);
                if (semi) {
                    size_t term = text[i + n - 1] == '\\' ? 2 : 1;
                    int closing = (size_t)(semi - (text + i)) + 1 >= n - term;
                    w.link.n = 0;
                    if (!closing && n < SGR_MAX)
                        rc = buf_add(&w.link, text + i, n);
                    if (rc == 0)
                        rc = buf_add(&w.cur, text + i, n);
                }
            }
            i += n;
        } else if (c == '\n') {
            rc = wd_emit(&w, w.cur.p, w.cur.n, &w.sgr, &w.link);
            w.cur.n = 0;
            if (rc == 0)
                rc = buf_add(&w.cur, w.sgr.p, w.sgr.n);
            if (rc == 0)
                rc = buf_add(&w.cur, w.link.p, w.link.n);
            w.curw = 0, w.brk = -1, w.prev_space = w.has_text = w.dropping = 0;
            i++;
        } else if (c == ' ' || c == '\t') {
            for (int k = 0; k < (c == '\t' ? 4 : 1) && rc == 0; k++)
                rc = add_space(&w);
            i++;
        } else if (c < 0x20 || c == 0x7f) {
            i++; /* other C0 controls would corrupt the screen */
        } else {
            uint32_t cp;
            int cw;
            size_t n = tui_utf8_decode(text + i, len - i, &cp);
            if (cp >= 0x80 && cp <= 0x9F) { /* C1 controls */
                i += n;
                continue;
            }
            n = tui_cluster_at(text + i, len - i, &cw);
            rc = add_char(&w, text + i, n, (size_t)cw);
            i += n;
        }
    }
    if (rc == 0)
        rc = tui_lines_add(out, w.cur.p ? w.cur.p : "", w.cur.n);
    free(w.cur.p);
    free(w.sgr.p);
    free(w.sgr_brk.p);
    free(w.link.p);
    free(w.link_brk.p);
    return rc;
}
