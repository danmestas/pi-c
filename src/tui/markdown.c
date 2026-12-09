/* Markdown for the terminal; see markdown.h.
 *
 * The text is split into lines and then into blocks (paragraph, heading,
 * fenced code, list, table, quote, rule); each block is rendered to styled
 * text and wrapped (tui_wrap carries the SGR state across breaks). Inline
 * spans (code, emphasis, links) are rendered by a small recursive scanner that
 * re-emits "reset + base style + active styles" at every change, so a base
 * style (a heading's, a quote's, the user-message background) survives them.
 * The spacing rules, markers and table layout follow Pi's markdown.ts. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include "tui/markdown.h"
#include "tui/theme.h"
#include "tui/highlight.h"
#include "tui/view.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define ESC "\x1b"
#define RESET ESC "[0m"
#define BOLD ESC "[1m"
#define MAX_COLS 32
#define MAX_DEPTH 12

typedef struct {
    char *p;
    size_t n, cap;
    int err;
} md_sb;

static void md_sb_add(md_sb *b, const char *s, size_t n) {
    if (b->err || n == 0) {
        return;
    }
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 128;
        char *grown;
        while (cap < b->n + n + 1) {
            cap *= 2;
        }
        if (!(grown = realloc(b->p, cap))) {
            b->err = 1;
            return;
        }
        b->p = grown;
        b->cap = cap;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
}

static void sb_puts(md_sb *b, const char *s) { md_sb_add(b, s, strlen(s)); }

typedef struct {
    const char *p;
    size_t n;
} span;

/* ---- inline ------------------------------------------------------------ */

typedef struct {
    unsigned bold : 1, italic : 1, strike : 1, link : 1, code : 1;
} istate;

static void st_emit(md_sb *o, const char *base, istate s) {
    sb_puts(o, RESET);
    sb_puts(o, base);
    if (s.bold) {
        sb_puts(o, BOLD);
    }
    if (s.italic) {
        sb_puts(o, ESC "[3m");
    }
    if (s.strike) {
        sb_puts(o, ESC "[9m");
    }
    if (s.link) {
        sb_puts(o, tui_fg(TUI_T_MD_LINK));
        sb_puts(o, ESC "[4m");
    }
    if (s.code) {
        sb_puts(o, tui_fg(TUI_T_MD_CODE));
    }
}

static int is_ws(char c) { return c == ' ' || c == '\t' || c == '\n'; }
static int is_punct(char c) { return c > 32 && c < 127 && !isalnum((unsigned char)c); }

/* The start of a run of exactly r backticks at or after i, or -1. */
static long code_close(const char *s, size_t n, size_t i, size_t r) {
    while (i < n) {
        if (s[i] == '`') {
            size_t k = 0;
            while (i + k < n && s[i + k] == '`') {
                k++;
            }
            if (k == r) {
                return (long)i;
            }
            i += k;
        } else {
            i++;
        }
    }
    return -1;
}

/* The next closing delimiter of d characters ch at or after from: the run's
 * start (its length in *rl), or -1. The closer is not preceded by a space,
 * and a "_" closer is not followed by a letter or digit. */
static long find_closer(const char *s, size_t n, size_t from, char ch, size_t d, size_t *rl) {
    size_t j = from;
    while (j < n) {
        if (s[j] == '\\' && j + 1 < n) {
            j += 2;
        } else if (s[j] == '`') {
            size_t r = 1;
            long k;
            while (j + r < n && s[j + r] == '`') {
                r++;
            }
            k = code_close(s, n, j + r, r);
            j = k >= 0 ? (size_t)k + r : j + r;
        } else if (s[j] == ch) {
            size_t r = 1;
            while (j + r < n && s[j + r] == ch) {
                r++;
            }
            if (j > from && !is_ws(s[j - 1]) && (ch == '~' ? r == d : r >= d) &&
                !(ch == '_' && j + r < n && isalnum((unsigned char)s[j + r]))) {
                *rl = r;
                return (long)j;
            }
            j += r;
        } else {
            j++;
        }
    }
    return -1;
}

/* s[i] == '[': the link text s[i+1..*te), its destination [*us, *ue) and the
 * index after the closing ")" in *after. 1 if it is a link. */
static int parse_link(const char *s, size_t n, size_t i, size_t *te, size_t *us, size_t *ue, size_t *after) {
    size_t j = i + 1, k;
    int depth = 1;
    while (j < n && depth > 0) {
        if (s[j] == '\\' && j + 1 < n) {
            j += 2;
            continue;
        }
        if (s[j] == '`') {
            size_t r = 1;
            long c;
            while (j + r < n && s[j + r] == '`') {
                r++;
            }
            c = code_close(s, n, j + r, r);
            j = c >= 0 ? (size_t)c + r : j + r;
            continue;
        }
        depth += s[j] == '[';
        depth -= s[j] == ']';
        j++;
    }
    if (depth != 0 || j >= n || s[j] != '(') {
        return 0;
    }
    *te = j - 1;
    k = j + 1;
    while (k < n && s[k] == ' ') {
        k++;
    }
    if (k < n && s[k] == '<') {
        *us = ++k;
        while (k < n && s[k] != '>' && s[k] != '\n') {
            k++;
        }
        if (k >= n || s[k] != '>') {
            return 0;
        }
        *ue = k++;
    } else {
        int pd = 0;
        *us = k;
        while (k < n && !is_ws(s[k]) && (s[k] != ')' || pd > 0)) {
            pd += s[k] == '(';
            pd -= s[k] == ')';
            k++;
        }
        *ue = k;
    }
    while (k < n && s[k] == ' ') {
        k++;
    }
    if (k < n && (s[k] == '"' || s[k] == '\'')) { /* a title: skipped */
        char q = s[k++];
        while (k < n && s[k] != q) {
            k++;
        }
        k += k < n;
        while (k < n && s[k] == ' ') {
            k++;
        }
    }
    if (k >= n || s[k] != ')' || *ue <= *us) {
        return 0;
    }
    *after = k + 1;
    return 1;
}

static void inl(md_sb *o, const char *s, size_t n, const tui_md_opts *c, const char *base, istate st, int depth);

/* A link: its text rendered with the link style; the destination as an OSC 8
 * hyperlink (a path as a file:// URL), in parentheses after the text when it
 * differs and the terminal does not draw the hyperlink (TUI_LINKS_TEXT: inside
 * it, TUI_LINKS_OFF: with no hyperlink at all). */
static void emit_link(md_sb *o, const char *txt, size_t tn, const char *url, size_t un, const tui_md_opts *c, const char *base,
                      istate st, int depth) {
    istate ls = st;
    char *clean = malloc(un + 1), *target, *open = NULL;
    size_t cn = 0;
    int same;
    if (!clean) {
        o->err = 1;
        return;
    }
    for (size_t i = 0; i < un; i++) { /* a control byte would end the OSC early */
        if ((unsigned char)url[i] > 0x20 && (unsigned char)url[i] != 0x7f) {
            clean[cn++] = url[i];
        }
    }
    clean[cn] = '\0';
    ls.link = 1;
    if (c->links && (target = tui_link_url(clean, cn))) {
        open = tui_link_open(target, strlen(target));
        free(target);
    }
    if (open) {
        sb_puts(o, open);
    }
    st_emit(o, base, ls);
    inl(o, txt, tn, c, base, ls, depth + 1);
    st_emit(o, base, st);
    if (!open || c->links != TUI_LINKS_DRAWN) {
        const char *cmp = strncmp(clean, "mailto:", 7) == 0 ? clean + 7 : clean;
        same = (tn == cn && memcmp(txt, clean, cn) == 0) || (tn == strlen(cmp) && memcmp(txt, cmp, tn) == 0);
        if (!same && cn > 0) {
            sb_puts(o, tui_fg(TUI_T_MD_LINK_URL));
            sb_puts(o, " (");
            md_sb_add(o, clean, cn);
            sb_puts(o, ")");
            if (open) { /* the url is part of the link: a click on it opens it too */
                sb_puts(o, ESC "]8;;" ESC "\\");
                free(open);
                open = NULL;
            }
            st_emit(o, base, st);
        }
    }
    if (open) {
        sb_puts(o, ESC "]8;;" ESC "\\");
        free(open);
    }
    free(clean);
}

static void inl(md_sb *o, const char *s, size_t n, const tui_md_opts *c, const char *base, istate st, int depth) {
    size_t i = 0;
    if (depth > MAX_DEPTH) {
        md_sb_add(o, s, n);
        return;
    }
    while (i < n && !o->err) {
        char ch = s[i];
        if (ch == '\\' && i + 1 < n && is_punct(s[i + 1])) {
            md_sb_add(o, c->preserve ? s + i : s + i + 1, c->preserve ? 2 : 1);
            i += 2;
        } else if (ch == '`') {
            size_t r = 1, cs, ce;
            long k;
            while (i + r < n && s[i + r] == '`') {
                r++;
            }
            k = code_close(s, n, i + r, r);
            if (k < 0) {
                md_sb_add(o, s + i, r);
                i += r;
                continue;
            }
            cs = i + r;
            ce = (size_t)k;
            if (ce - cs >= 2 && s[cs] == ' ' && s[ce - 1] == ' ') {
                cs++;
                ce--;
            }
            {
                istate cstate = st;
                cstate.code = 1;
                st_emit(o, base, cstate);
                for (size_t q = cs; q < ce; q++) {
                    md_sb_add(o, s[q] == '\n' ? " " : s + q, 1);
                }
                st_emit(o, base, st);
            }
            i = (size_t)k + r;
        } else if (ch == '*' || ch == '_' || ch == '~') {
            size_t r = 1, d, lit, rl = 0;
            long k;
            int open;
            while (i + r < n && s[i + r] == ch) {
                r++;
            }
            d = ch == '~' ? 2 : r > 3 ? 3 : r;
            open = (ch == '~' ? r == 2 : 1) && i + r < n && !is_ws(s[i + r]) &&
                   !(ch == '_' && i > 0 && isalnum((unsigned char)s[i - 1]));
            lit = r - d;
            k = open ? find_closer(s, n, i + r, ch, d, &rl) : -1;
            if (k < 0) {
                md_sb_add(o, s + i, r);
                i += r;
                continue;
            }
            md_sb_add(o, s + i, lit);
            {
                istate ns = st;
                size_t cs = i + r, ce = (size_t)k + (rl - d);
                if (ch == '~') {
                    ns.strike = 1;
                } else if (d == 3) {
                    ns.bold = ns.italic = 1;
                } else if (d == 2) {
                    ns.bold = 1;
                } else {
                    ns.italic = 1;
                }
                st_emit(o, base, ns);
                inl(o, s + cs, ce - cs, c, base, ns, depth + 1);
                st_emit(o, base, st);
            }
            i = (size_t)k + rl;
        } else if (ch == '[' || (ch == '!' && i + 1 < n && s[i + 1] == '[')) {
            size_t b0 = ch == '!' ? i + 1 : i, te, us, ue, after;
            if (parse_link(s, n, b0, &te, &us, &ue, &after)) {
                if (ch == '!') { /* an image: its alt text */
                    inl(o, s + b0 + 1, te - b0 - 1, c, base, st, depth + 1);
                } else {
                    emit_link(o, s + b0 + 1, te - b0 - 1, s + us, ue - us, c, base, st, depth);
                }
                i = after;
            } else {
                md_sb_add(o, s + i, 1);
                i++;
            }
        } else if (ch == '<') {
            size_t j = i + 1;
            while (j < n && s[j] != '>' && !is_ws(s[j]) && s[j] != '<') {
                j++;
            }
            if (j < n && s[j] == '>' && (strncmp(s + i + 1, "http://", 7) == 0 || strncmp(s + i + 1, "https://", 8) == 0 ||
                                          strncmp(s + i + 1, "mailto:", 7) == 0)) {
                emit_link(o, s + i + 1, j - i - 1, s + i + 1, j - i - 1, c, base, st, depth);
                i = j + 1;
            } else {
                md_sb_add(o, s + i, 1);
                i++;
            }
        } else if (ch == 'h' && !st.link && (i == 0 || !isalnum((unsigned char)s[i - 1])) && n - i > 8 && /* a link's own text is not linked again */
                   (strncmp(s + i, "http://", 7) == 0 || strncmp(s + i, "https://", 8) == 0)) {
            size_t j = i;
            int pd = 0;
            while (j < n && !is_ws(s[j]) && s[j] != '<') {
                pd += s[j] == '(';
                if (s[j] == ')' && pd == 0) {
                    break;
                }
                pd -= s[j] == ')';
                j++;
            }
            while (j > i && strchr(".,;:!?'\"", s[j - 1])) {
                j--;
            }
            emit_link(o, s + i, j - i, s + i, j - i, c, base, st, depth);
            i = j;
        } else {
            md_sb_add(o, s + i, 1);
            i++;
        }
    }
}

/* ---- block recognition ------------------------------------------------- */

static size_t indent_of(span l) {
    size_t k = 0;
    while (k < l.n && l.p[k] == ' ') {
        k++;
    }
    return k;
}

static int blank(span l) { return indent_of(l) == l.n; }

static int fence_open(span l, char *ch, size_t *cnt, size_t *info) {
    size_t k = indent_of(l), r = 0;
    if (k > 3 || k >= l.n || (l.p[k] != '`' && l.p[k] != '~')) {
        return 0;
    }
    *ch = l.p[k];
    while (k + r < l.n && l.p[k + r] == *ch) {
        r++;
    }
    if (r < 3) {
        return 0;
    }
    if (*ch == '`') { /* an info string holds no backtick: ``` a ``` is inline code */
        for (size_t q = k + r; q < l.n; q++) {
            if (l.p[q] == '`') {
                return 0;
            }
        }
    }
    *cnt = r;
    *info = k + r;
    return 1;
}

static int fence_close(span l, char ch, size_t cnt) {
    size_t k = indent_of(l), r = 0;
    if (k > 3) {
        return 0;
    }
    while (k + r < l.n && l.p[k + r] == ch) {
        r++;
    }
    if (r < cnt) {
        return 0;
    }
    for (size_t q = k + r; q < l.n; q++) {
        if (l.p[q] != ' ') {
            return 0;
        }
    }
    return 1;
}

static int is_hr(span l) {
    size_t k = indent_of(l), cnt = 0;
    char m;
    if (k > 3 || k >= l.n || (l.p[k] != '-' && l.p[k] != '*' && l.p[k] != '_')) {
        return 0;
    }
    m = l.p[k];
    for (; k < l.n; k++) {
        if (l.p[k] == m) {
            cnt++;
        } else if (l.p[k] != ' ') {
            return 0;
        }
    }
    return cnt >= 3;
}

static int heading_of(span l, size_t *text_at) {
    size_t k = indent_of(l), h = 0;
    if (k > 3) {
        return 0;
    }
    while (k + h < l.n && l.p[k + h] == '#') {
        h++;
    }
    if (h < 1 || h > 6 || (k + h < l.n && l.p[k + h] != ' ')) {
        return 0;
    }
    *text_at = k + h;
    return (int)h;
}

static int is_quote(span l) {
    size_t k = indent_of(l);
    return k <= 3 && k < l.n && l.p[k] == '>';
}

typedef struct {
    int ordered;
    long num;
    char mark;       /* the bullet, or the delimiter after the number */
    size_t indent;   /* of the marker */
    size_t off;      /* where the item's content starts in its first line */
} marker;

static int list_marker(span l, marker *m) {
    size_t k = indent_of(l), j;
    if (k > 3 || k >= l.n || is_hr(l)) {
        return 0;
    }
    m->indent = k;
    if (l.p[k] == '-' || l.p[k] == '+' || l.p[k] == '*') {
        m->ordered = 0;
        m->mark = l.p[k];
        m->num = 0;
        j = k + 1;
    } else if (isdigit((unsigned char)l.p[k])) {
        size_t d = 0;
        m->num = 0;
        while (k + d < l.n && isdigit((unsigned char)l.p[k + d]) && d < 9) {
            m->num = m->num * 10 + (l.p[k + d] - '0');
            d++;
        }
        if (k + d >= l.n || (l.p[k + d] != '.' && l.p[k + d] != ')')) {
            return 0;
        }
        m->ordered = 1;
        m->mark = l.p[k + d];
        j = k + d + 1;
    } else {
        return 0;
    }
    if (j < l.n && l.p[j] != ' ') {
        return 0;
    }
    {
        size_t sp = 0;
        while (j + sp < l.n && l.p[j + sp] == ' ') {
            sp++;
        }
        m->off = j + (sp == 0 || sp > 4 ? 1 : sp);
        if (sp >= l.n - j) { /* only the marker */
            m->off = j + 1;
        }
    }
    return 1;
}

/* Starts another block (so a paragraph ends before it). A list interrupts a
 * paragraph only when it has content and, if numbered, starts at 1. */
static int block_start(const span *L, size_t n, size_t i) {
    char ch;
    size_t cnt, info, at;
    marker m;
    (void)n;
    if (fence_open(L[i], &ch, &cnt, &info) || heading_of(L[i], &at) || is_hr(L[i]) || is_quote(L[i])) {
        return 1;
    }
    if (list_marker(L[i], &m) && (!m.ordered || m.num == 1) && m.off < L[i].n) {
        span rest = {L[i].p + m.off, L[i].n - m.off};
        return !blank(rest);
    }
    return 0;
}

static size_t split_row(span l, span *cells, size_t max) {
    size_t n = 0, i = 0, a;
    while (i < l.n && l.p[i] == ' ') {
        i++;
    }
    if (i < l.n && l.p[i] == '|') {
        i++;
    }
    a = i;
    for (; i <= l.n; i++) {
        if (i == l.n || (l.p[i] == '|' && (i == 0 || l.p[i - 1] != '\\'))) {
            size_t s = a, e = i;
            if (i == l.n && e == s) { /* nothing after the last pipe */
                break;
            }
            while (s < e && l.p[s] == ' ') {
                s++;
            }
            while (e > s && l.p[e - 1] == ' ') {
                e--;
            }
            if (n < max) {
                cells[n].p = l.p + s;
                cells[n].n = e - s;
                n++;
            }
            a = i + 1;
        }
    }
    return n;
}

static int is_separator(span l, size_t want) {
    span cells[MAX_COLS];
    size_t n;
    if (memchr(l.p, '-', l.n) == NULL || memchr(l.p, '|', l.n) == NULL) {
        return 0;
    }
    n = split_row(l, cells, MAX_COLS);
    if (n != want) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        size_t dashes = 0;
        for (size_t k = 0; k < cells[i].n; k++) {
            char c = cells[i].p[k];
            if (c == '-') {
                dashes++;
            } else if (c != ':') {
                return 0;
            }
        }
        if (!dashes) {
            return 0;
        }
    }
    return 1;
}

static int table_at(const span *L, size_t n, size_t i) {
    span cells[MAX_COLS];
    size_t cols;
    if (i + 1 >= n || !memchr(L[i].p, '|', L[i].n)) {
        return 0;
    }
    cols = split_row(L[i], cells, MAX_COLS);
    return cols > 0 && is_separator(L[i + 1], cols);
}

enum { T_SPACE, T_PARA, T_HEAD, T_CODE, T_LIST, T_TABLE, T_QUOTE, T_HR };

typedef struct {
    int type;
    size_t a, b; /* lines [a, b) */
} md_tok;

typedef struct {
    size_t a, b; /* lines of the item */
    marker m;
} md_item;

/* The items of the list that starts at line i; returns its end line. *loose:
 * a blank line separates two items. */
static size_t list_scan(const span *L, size_t n, size_t i, md_item **items, size_t *nitems, int *loose) {
    marker first, m;
    size_t j = i, cnt = 0, cap = 0;
    md_item *v = NULL;
    *loose = 0;
    (void)list_marker(L[i], &first);
    while (j < n) {
        size_t start = j, off, k;
        int sibling = 0;
        if (!list_marker(L[j], &m) || m.ordered != first.ordered) {
            break;
        }
        off = m.off;
        j++;
        while (j < n) {
            if (blank(L[j])) {
                k = j;
                while (k < n && blank(L[k])) {
                    k++;
                }
                if (k >= n) {
                    break;
                }
                if (indent_of(L[k]) >= off) {
                    j = k;
                    continue;
                }
                {
                    marker nm;
                    if (list_marker(L[k], &nm) && nm.ordered == first.ordered) {
                        *loose = 1;
                        sibling = 1;
                    }
                }
                break;
            }
            if (indent_of(L[j]) >= off) {
                j++;
                continue;
            }
            {
                marker nm;
                if (list_marker(L[j], &nm)) {
                    sibling = nm.ordered == first.ordered;
                    break;
                }
            }
            if (block_start(L, n, j)) {
                break;
            }
            j++; /* a lazy continuation of the item's paragraph */
        }
        if (cnt == cap) {
            md_item *g = realloc(v, (cap ? cap * 2 : 8) * sizeof *v);
            if (!g) {
                free(v);
                *items = NULL;
                *nitems = 0;
                return n;
            }
            v = g;
            cap = cap ? cap * 2 : 8;
        }
        v[cnt].a = start;
        v[cnt].b = j;
        v[cnt++].m = m;
        if (sibling) {
            while (j < n && blank(L[j])) {
                j++;
            }
        } else {
            break;
        }
    }
    *items = v;
    *nitems = cnt;
    return j;
}

static size_t tokenize(const span *L, size_t n, md_tok **out) {
    size_t i = 0, cnt = 0, cap = 0;
    md_tok *v = NULL;
    *out = NULL;
    while (i < n) {
        md_tok t = {T_PARA, i, i + 1};
        marker lm;
        char ch;
        size_t cnt_f, info, at;
        if (blank(L[i])) {
            while (i < n && blank(L[i])) {
                i++;
            }
            if (cnt == 0 || i >= n) {
                continue; /* leading and trailing blank lines make no block */
            }
            t = (md_tok){T_SPACE, i - 1, i};
        } else if (fence_open(L[i], &ch, &cnt_f, &info)) {
            size_t j = i + 1;
            while (j < n && !fence_close(L[j], ch, cnt_f)) {
                j++;
            }
            t.type = T_CODE;
            t.b = j < n ? j + 1 : n;
            i = t.b;
        } else if (heading_of(L[i], &at)) {
            t.type = T_HEAD;
            i++;
        } else if (is_hr(L[i])) {
            t.type = T_HR;
            i++;
        } else if (is_quote(L[i])) {
            size_t j = i + 1;
            while (j < n && !blank(L[j]) && (is_quote(L[j]) || !block_start(L, n, j))) {
                j++;
            }
            t.type = T_QUOTE;
            t.b = j;
            i = j;
        } else if (list_marker(L[i], &lm)) {
            md_item *items;
            size_t nitems, e;
            int loose;
            e = list_scan(L, n, i, &items, &nitems, &loose);
            free(items);
            t.type = T_LIST;
            t.b = e > i ? e : i + 1;
            i = t.b;
        } else if (table_at(L, n, i)) {
            size_t j = i + 2;
            while (j < n && !blank(L[j]) && memchr(L[j].p, '|', L[j].n)) {
                j++;
            }
            t.type = T_TABLE;
            t.b = j;
            i = j;
        } else {
            size_t j = i + 1;
            while (j < n && !blank(L[j]) && !block_start(L, n, j) && !table_at(L, n, j)) {
                j++;
            }
            t.b = j;
            i = j;
        }
        if (cnt == cap) {
            md_tok *g = realloc(v, (cap ? cap * 2 : 16) * sizeof *v);
            if (!g) {
                free(v);
                return 0;
            }
            v = g;
            cap = cap ? cap * 2 : 16;
        }
        v[cnt++] = t;
    }
    *out = v;
    return cnt;
}

/* ---- rendering --------------------------------------------------------- */

static int render_blocks(const span *L, size_t n, size_t w, const tui_md_opts *c, const char *base, int item_mode, int depth,
                         tui_lines *out);

/* b wrapped to w; with links, bare URLs and paths in it become links first. */
static int add_text(tui_lines *out, md_sb *b, size_t w, int links) {
    int rc;
    size_t n = 0;
    char *linked = NULL;
    if (b->err) {
        return -1;
    }
    if (links && b->p) {
        linked = tui_linkify(b->p, b->n, &n);
    }
    rc = linked ? tui_wrap(linked, n, w ? w : 1, out) : tui_wrap(b->p ? b->p : "", b->n, w ? w : 1, out);
    free(linked);
    return rc;
}

static int render_para(const span *L, size_t a, size_t b, size_t w, const tui_md_opts *c, const char *base, tui_lines *out) {
    md_sb t = {0}, o = {0};
    int rc;
    istate st = {0};
    for (size_t i = a; i < b; i++) {
        size_t k = indent_of(L[i]), e = L[i].n;
        while (e > k && L[i].p[e - 1] == ' ') {
            e--;
        }
        if (i > a) {
            sb_puts(&t, "\n");
        }
        md_sb_add(&t, L[i].p + k, e - k);
    }
    sb_puts(&o, base);
    inl(&o, t.p ? t.p : "", t.n, c, base, st, 0);
    rc = add_text(out, &o, w, c->links);
    free(t.p);
    free(o.p);
    return rc;
}

static int render_heading(span l, size_t w, const tui_md_opts *c, const char *base, tui_lines *out) {
    size_t at, e = l.n, s;
    int h = heading_of(l, &at), rc;
    char style[320];
    md_sb o = {0};
    istate st = {0};
    (void)snprintf(style, sizeof style, "%s%s%s", base, h == 1 ? ESC "[1m" ESC "[4m" : ESC "[1m", tui_fg(TUI_T_MD_HEADING));
    while (e > at && l.p[e - 1] == ' ') {
        e--;
    }
    {
        size_t q = e;
        while (q > at && l.p[q - 1] == '#') {
            q--;
        }
        if (q < e && (q == at || l.p[q - 1] == ' ')) { /* a closing run of # */
            e = q;
            while (e > at && l.p[e - 1] == ' ') {
                e--;
            }
        }
    }
    s = at;
    while (s < e && l.p[s] == ' ') {
        s++;
    }
    sb_puts(&o, style);
    if (h >= 3) {
        for (int i = 0; i < h; i++) {
            sb_puts(&o, "#");
        }
        sb_puts(&o, " ");
    }
    inl(&o, l.p + s, e - s, c, style, st, 0);
    rc = add_text(out, &o, w, c->links);
    free(o.p);
    return rc;
}

static int render_code(const span *L, size_t a, size_t b, size_t w, int links, tui_lines *out) {
    char ch;
    size_t cnt, info, lang_s, lang_e, last = b, first = a + 1;
    int rc = 0;
    md_sb h = {0};
    (void)fence_open(L[a], &ch, &cnt, &info);
    lang_s = info;
    while (lang_s < L[a].n && L[a].p[lang_s] == ' ') {
        lang_s++;
    }
    lang_e = lang_s;
    while (lang_e < L[a].n && L[a].p[lang_e] != ' ') {
        lang_e++;
    }
    if (b - a >= 2 && fence_close(L[b - 1], ch, cnt)) {
        last = b - 1;
    } else if (last > first) { /* streaming: a partial closing fence is not code */
        span t = L[last - 1];
        size_t k = indent_of(t), r = 0;
        while (k + r < t.n && t.p[k + r] == ch) {
            r++;
        }
        if (r > 0 && r < 3 && k + r == t.n) {
            last--;
        }
    }
    sb_puts(&h, tui_fg(TUI_T_MD_CODE_BLOCK_BORDER));
    sb_puts(&h, "```");
    md_sb_add(&h, L[a].p + lang_s, lang_e - lang_s);
    sb_puts(&h, RESET);
    rc |= add_text(out, &h, w, 0) != 0;
    free(h.p);
    if (last > first && lang_e > lang_s) {
        char *lang = malloc(lang_e - lang_s + 1);
        if (!lang) {
            return -1;
        }
        memcpy(lang, L[a].p + lang_s, lang_e - lang_s);
        lang[lang_e - lang_s] = '\0';
        if (tui_highlight_known(lang)) {
            md_sb body = {0};
            char *hl = NULL;
            size_t hn = 0, s = 0;
            tui_hl_theme hlt;
            tui_hl_theme_current(&hlt);
            for (size_t i = first; i < last; i++) {
                if (i > first) {
                    sb_puts(&body, "\n");
                }
                md_sb_add(&body, L[i].p, L[i].n);
            }
            if (body.err || tui_highlight(lang, body.p ? body.p : "", body.n, &hlt, &hl, &hn) != 0) {
                free(body.p);
                free(lang);
                return -1;
            }
            while (s <= hn) { /* each highlighted line is self-contained */
                size_t e = s;
                md_sb t = {0};
                while (e < hn && hl[e] != '\n') {
                    e++;
                }
                sb_puts(&t, "  ");
                md_sb_add(&t, hl + s, e - s);
                rc |= add_text(out, &t, w, links) != 0;
                free(t.p);
                s = e + 1;
            }
            first = last;
            free(hl);
            free(body.p);
        }
        free(lang);
    }
    for (size_t i = first; i < last; i++) {
        md_sb t = {0};
        sb_puts(&t, "  ");
        sb_puts(&t, tui_fg(TUI_T_MD_CODE_BLOCK));
        md_sb_add(&t, L[i].p, L[i].n);
        sb_puts(&t, RESET);
        rc |= add_text(out, &t, w, links) != 0;
        free(t.p);
    }
    {
        char fence[64];
        (void)snprintf(fence, sizeof fence, "%s```" RESET, tui_fg(TUI_T_MD_CODE_BLOCK_BORDER));
        rc |= tui_lines_add(out, fence, strlen(fence)) != 0;
    }
    return rc ? -1 : 0;
}

static int render_quote(const span *L, size_t a, size_t b, size_t w, const tui_md_opts *c, const char *base, int depth,
                        tui_lines *out) {
    span *in = calloc(b - a ? b - a : 1, sizeof *in);
    tui_lines tmp = {NULL, 0, 0};
    char qbase[256];
    int rc = 0;
    if (!in) {
        return -1;
    }
    for (size_t i = a; i < b; i++) {
        size_t k = indent_of(L[i]);
        if (k <= 3 && k < L[i].n && L[i].p[k] == '>') {
            k++;
            if (k < L[i].n && L[i].p[k] == ' ') {
                k++;
            }
            in[i - a] = (span){L[i].p + k, L[i].n - k};
        } else {
            in[i - a] = L[i];
        }
    }
    (void)snprintf(qbase, sizeof qbase, "%s%s" ESC "[3m", base, tui_fg(TUI_T_MD_QUOTE));
    if (w < 3) {
        rc = render_blocks(in, b - a, w, c, qbase, 0, depth + 1, out);
    } else {
        rc = render_blocks(in, b - a, w - 2, c, qbase, 0, depth + 1, &tmp);
        while (tmp.n > 0 && tmp.lines[tmp.n - 1][0] == '\0') {
            free(tmp.lines[--tmp.n]);
        }
        for (size_t i = 0; rc == 0 && i < tmp.n; i++) {
            md_sb l = {0};
            sb_puts(&l, tui_fg(TUI_T_MD_QUOTE_BORDER));
            sb_puts(&l, "\xe2\x94\x82 " RESET);
            sb_puts(&l, tmp.lines[i]);
            rc = l.err || tui_lines_add(out, l.p, l.n) != 0 ? -1 : 0;
            free(l.p);
        }
    }
    tui_lines_clear(&tmp);
    free(in);
    return rc;
}

static int add_item_line(tui_lines *out, const char *prefix, const char *line) {
    md_sb l = {0};
    int rc;
    sb_puts(&l, prefix);
    sb_puts(&l, line);
    rc = l.err || tui_lines_add(out, l.p ? l.p : "", l.n) != 0 ? -1 : 0;
    free(l.p);
    return rc;
}

static int render_list(const span *L, size_t a, size_t b, size_t w, const tui_md_opts *c, const char *base, int depth,
                       tui_lines *out) {
    md_item *items;
    size_t nitems;
    int loose, rc = 0;
    long start;
    (void)b;
    (void)list_scan(L, b, a, &items, &nitems, &loose);
    if (!items) {
        return -1;
    }
    start = items[0].m.ordered ? items[0].m.num : 0;
    for (size_t x = 0; x < nitems && rc == 0; x++) {
        const md_item *it = &items[x];
        size_t nb = it->b - it->a;
        span *body = calloc(nb ? nb : 1, sizeof *body);
        char marker_s[40], task[8] = "", prefix[128], cont[128];
        size_t ind = 4 * (size_t)depth, mw, iw;
        md_tok *toks = NULL;
        size_t nt;
        int any = 0;
        if (!body) {
            rc = -1;
            break;
        }
        for (size_t i = 0; i < nb; i++) {
            span l = L[it->a + i];
            if (i == 0) {
                body[0] = (span){l.p + (it->m.off < l.n ? it->m.off : l.n), it->m.off < l.n ? l.n - it->m.off : 0};
            } else {
                size_t k = indent_of(l);
                size_t cut = k >= it->m.off ? it->m.off : k;
                body[i] = (span){l.p + cut, l.n - cut};
            }
        }
        if (nb > 0 && body[0].n >= 3 && body[0].p[0] == '[' && (body[0].p[1] == ' ' || body[0].p[1] == 'x' || body[0].p[1] == 'X') &&
            body[0].p[2] == ']' && (body[0].n == 3 || body[0].p[3] == ' ')) {
            (void)snprintf(task, sizeof task, "[%c] ", body[0].p[1] == ' ' ? ' ' : 'x');
            body[0].p += body[0].n > 3 ? 4 : 3;
            body[0].n -= body[0].n > 3 ? 4 : 3;
        }
        if (it->m.ordered) {
            if (c->preserve) {
                (void)snprintf(marker_s, sizeof marker_s, "%ld%c ", it->m.num, it->m.mark);
            } else {
                (void)snprintf(marker_s, sizeof marker_s, "%ld. ", start + (long)x);
            }
        } else {
            (void)snprintf(marker_s, sizeof marker_s, "%c ", c->preserve ? it->m.mark : '-');
        }
        (void)snprintf(prefix, sizeof prefix, "%*s" RESET "%s%s%s" RESET "%s%s", (int)(ind > 100 ? 100 : ind), "", base,
                       tui_fg(TUI_T_MD_LIST_BULLET), marker_s, base, task);
        mw = tui_width(prefix, strlen(prefix));
        (void)snprintf(cont, sizeof cont, "%*s", (int)(mw > 120 ? 120 : mw), "");
        iw = w > mw ? w - mw : 1;
        nt = tokenize(body, nb, &toks);
        for (size_t t = 0; t < nt && rc == 0; t++) {
            tui_lines tmp = {NULL, 0, 0};
            if (toks[t].type == T_SPACE) {
                continue;
            }
            if (toks[t].type == T_LIST) {
                rc = depth < MAX_DEPTH ? render_list(body, toks[t].a, toks[t].b, w, c, base, depth + 1, out) : 0;
                any = 1;
                continue;
            }
            rc = render_blocks(body + toks[t].a, toks[t].b - toks[t].a, iw, c, base, 1, depth + 1, &tmp);
            for (size_t i = 0; rc == 0 && i < tmp.n; i++) {
                rc = add_item_line(out, any ? cont : prefix, tmp.lines[i]);
                any = 1;
            }
            tui_lines_clear(&tmp);
        }
        free(toks);
        if (rc == 0 && !any) {
            rc = tui_lines_add(out, prefix, strlen(prefix)) != 0 ? -1 : 0;
        }
        if (rc == 0 && loose && x + 1 < nitems) {
            rc = tui_lines_add(out, "", 0) != 0 ? -1 : 0;
        }
        free(body);
    }
    free(items);
    return rc;
}

typedef struct {
    char *s;
    size_t w;
} cell;

static size_t longest_word(const char *s, size_t cap) {
    size_t best = 0, i = 0, n = strlen(s);
    while (i < n) {
        size_t j;
        while (i < n && is_ws(s[i])) {
            i++;
        }
        j = i;
        while (j < n && !is_ws(s[j])) {
            j++;
        }
        if (j > i) {
            size_t ww = tui_width(s + i, j - i);
            if (ww > best) {
                best = ww;
            }
        }
        i = j;
    }
    return best < cap ? best : cap;
}

static int render_table(const span *L, size_t a, size_t b, size_t w, const tui_md_opts *c, const char *base, tui_lines *out) {
    span hs[MAX_COLS], rs[MAX_COLS], seps[MAX_COLS];
    size_t ncols = split_row(L[a], hs, MAX_COLS), nrows = b - a - 2, avail, border, ncells, nat[MAX_COLS], minw[MAX_COLS],
           colw[MAX_COLS], nsep;
    int align[MAX_COLS];
    cell *cells;
    tui_lines *wrapped = NULL;
    size_t *row_h = NULL;
    int rc = 0, any_wrapped = 0;
    istate st = {0}, hst = {0};
    hst.bold = 1;
    border = 3 * ncols + 1;
    if (ncols == 0) {
        return 0;
    }
    if (w < border + ncols) { /* too narrow for a table: each row as "Header: cell" lines */
        for (size_t r = 1; r <= nrows && rc == 0; r++) {
            size_t got = split_row(L[a + 1 + r], rs, MAX_COLS);
            for (size_t k = 0; k < ncols && k < got && rc == 0; k++) {
                md_sb t = {0};
                sb_puts(&t, BOLD);
                inl(&t, hs[k].p, hs[k].n, c, base, st, 0);
                sb_puts(&t, ": " RESET);
                inl(&t, rs[k].p, rs[k].n, c, base, st, 0);
                rc = add_text(out, &t, w, c->links);
                free(t.p);
            }
            if (rc == 0 && r < nrows) {
                rc = tui_lines_add(out, "", 0) != 0 ? -1 : 0;
            }
        }
        return rc;
    }
    nsep = split_row(L[a + 1], seps, MAX_COLS);
    for (size_t k = 0; k < ncols; k++) {
        align[k] = 0;
        if (k < nsep && seps[k].n >= 2) {
            int left = seps[k].p[0] == ':';
            int right = seps[k].p[seps[k].n - 1] == ':';
            if (left && right) {
                align[k] = 1;
            } else if (right) {
                align[k] = 2;
            }
        }
    }
    avail = w - border;
    ncells = ncols * (nrows + 1);
    cells = calloc(ncells, sizeof *cells);
    wrapped = calloc(ncells, sizeof *wrapped);
    row_h = calloc(nrows + 1, sizeof *row_h);
    if (!cells || !wrapped || !row_h) {
        free(cells);
        free(wrapped);
        free(row_h);
        return -1;
    }
    for (size_t r = 0; r <= nrows; r++) {
        span row = L[r == 0 ? a : a + 1 + r];
        size_t got = split_row(row, r == 0 ? hs : rs, MAX_COLS);
        span *cs = r == 0 ? hs : rs;
        for (size_t k = 0; k < ncols; k++) {
            md_sb o = {0};
            if (r == 0) {
                st_emit(&o, base, hst);
            } else if (base[0]) {
                sb_puts(&o, base);
            }
            if (k < got) {
                inl(&o, cs[k].p, cs[k].n, c, base, r == 0 ? hst : st, 0);
            }
            cells[r * ncols + k].s = o.p ? o.p : strdup("");
            cells[r * ncols + k].w = tui_width(cells[r * ncols + k].s, strlen(cells[r * ncols + k].s));
        }
    }
    for (size_t k = 0; k < ncols; k++) {
        nat[k] = 0;
        minw[k] = 1;
        for (size_t r = 0; r <= nrows; r++) {
            const cell *ce = &cells[r * ncols + k];
            size_t lw = longest_word(ce->s, 30);
            nat[k] = ce->w > nat[k] ? ce->w : nat[k];
            minw[k] = lw > minw[k] ? lw : minw[k];
        }
    }
    {
        size_t min_total = 0, total_nat = border, eff[MAX_COLS];
        for (size_t k = 0; k < ncols; k++) {
            eff[k] = nat[k] > minw[k] ? nat[k] : minw[k];
            min_total += minw[k];
            total_nat += eff[k];
        }
        if (min_total > avail) { /* shrink every column's floor to fit */
            size_t floorw[MAX_COLS], weight = 0, remaining = avail - ncols, given = 0;
            for (size_t k = 0; k < ncols; k++) {
                floorw[k] = 1;
                weight += minw[k] - 1;
            }
            for (size_t k = 0; k < ncols; k++) {
                size_t grow = weight ? ((minw[k] - 1) * remaining) / weight : 0;
                floorw[k] += grow;
                given += grow;
            }
            for (size_t k = 0; given < remaining && k < ncols; k++, given++) {
                floorw[k]++;
            }
            min_total = 0;
            for (size_t k = 0; k < ncols; k++) {
                minw[k] = floorw[k];
                eff[k] = nat[k] > minw[k] ? nat[k] : minw[k];
                min_total += floorw[k];
            }
        }
        if (total_nat <= w) {
            for (size_t k = 0; k < ncols; k++) {
                colw[k] = eff[k];
            }
        } else {
            /* Lock columns that fit inside an equal share of the remaining space first, so short
             * label columns stay unwrapped and wide prose columns share everything left over. */
            int locked[MAX_COLS];
            size_t rem_avail = avail, rem_min = min_total, rem_cnt = ncols;
            for (size_t k = 0; k < ncols; k++) {
                locked[k] = 0;
            }
            for (;;) {
                int changed = 0;
                size_t share = rem_cnt ? rem_avail / rem_cnt : 0;
                for (size_t k = 0; k < ncols; k++) {
                    if (!locked[k] && eff[k] <= share && rem_avail >= eff[k] &&
                        rem_avail - eff[k] >= rem_min - minw[k]) {
                        colw[k] = eff[k];
                        locked[k] = 1;
                        rem_avail -= eff[k];
                        rem_min -= minw[k];
                        rem_cnt--;
                        changed = 1;
                    }
                }
                if (!changed || rem_cnt == 0) {
                    break;
                }
            }
            if (rem_cnt > 0) {
                size_t potential = 0, extra = rem_avail > rem_min ? rem_avail - rem_min : 0, alloc = 0, remaining;
                for (size_t k = 0; k < ncols; k++) {
                    if (!locked[k]) {
                        potential += eff[k] > minw[k] ? eff[k] - minw[k] : 0;
                    }
                }
                for (size_t k = 0; k < ncols; k++) {
                    if (!locked[k]) {
                        size_t delta = eff[k] > minw[k] ? eff[k] - minw[k] : 0;
                        colw[k] = minw[k] + (potential ? delta * extra / potential : 0);
                        alloc += colw[k];
                    }
                }
                remaining = rem_avail > alloc ? rem_avail - alloc : 0;
                while (remaining > 0) {
                    int grew = 0;
                    for (size_t k = 0; k < ncols && remaining > 0; k++) {
                        if (!locked[k] && colw[k] < eff[k]) {
                            colw[k]++;
                            remaining--;
                            grew = 1;
                        }
                    }
                    if (!grew) {
                        break;
                    }
                }
            }
        }
    }
    for (size_t r = 0; r <= nrows && rc == 0; r++) {
        size_t height = 1;
        for (size_t k = 0; k < ncols; k++) {
            tui_lines *wl = &wrapped[r * ncols + k];
            rc |= tui_wrap(cells[r * ncols + k].s, strlen(cells[r * ncols + k].s), colw[k], wl) != 0;
            if (wl->n > height) {
                height = wl->n;
            }
        }
        row_h[r] = height;
        if (r > 0 && height > 1) {
            any_wrapped = 1;
        }
    }
    if (rc == 0) {
        const char *l[3][3] = {{"\xe2\x95\xad", "\xe2\x94\xac", "\xe2\x95\xae"},
                               {"\xe2\x94\x9c", "\xe2\x94\xbc", "\xe2\x94\xa4"},
                               {"\xe2\x95\xb0", "\xe2\x94\xb4", "\xe2\x95\xaf"}};
        const char *bc = tui_fg(TUI_T_BORDER_MUTED);
        md_sb top = {0}, mid = {0}, bot = {0};
        sb_puts(&top, bc);
        sb_puts(&mid, bc);
        sb_puts(&bot, bc);
        sb_puts(&top, l[0][0]);
        sb_puts(&mid, l[1][0]);
        sb_puts(&bot, l[2][0]);
        for (size_t k = 0; k < ncols; k++) {
            for (size_t q = 0; q < colw[k] + 2; q++) {
                sb_puts(&top, "\xe2\x94\x80");
                sb_puts(&mid, "\xe2\x94\x80");
                sb_puts(&bot, "\xe2\x94\x80");
            }
            sb_puts(&top, l[0][k + 1 < ncols ? 1 : 2]);
            sb_puts(&mid, l[1][k + 1 < ncols ? 1 : 2]);
            sb_puts(&bot, l[2][k + 1 < ncols ? 1 : 2]);
        }
        sb_puts(&top, RESET);
        sb_puts(&mid, RESET);
        sb_puts(&bot, RESET);
        rc |= top.err || tui_lines_add(out, top.p, top.n) != 0;
        for (size_t r = 0; r <= nrows && rc == 0; r++) {
            for (size_t y = 0; y < row_h[r] && rc == 0; y++) {
                md_sb row = {0};
                sb_puts(&row, bc);
                sb_puts(&row, "\xe2\x94\x82" RESET " ");
                for (size_t k = 0; k < ncols; k++) {
                    const tui_lines *wl = &wrapped[r * ncols + k];
                    const char *txt = y < wl->n ? wl->lines[y] : "";
                    size_t tw = tui_width(txt, strlen(txt));
                    size_t pad = tw < colw[k] ? colw[k] - tw : 0;
                    size_t lpad = align[k] == 2 ? pad : align[k] == 1 ? pad / 2 : 0;
                    size_t rpad = pad - lpad;
                    for (size_t q = 0; q < lpad; q++) {
                        sb_puts(&row, " ");
                    }
                    sb_puts(&row, txt);
                    sb_puts(&row, RESET);
                    for (size_t q = 0; q < rpad; q++) {
                        sb_puts(&row, " ");
                    }
                    sb_puts(&row, " ");
                    sb_puts(&row, bc);
                    sb_puts(&row, k + 1 < ncols ? "\xe2\x94\x82" RESET " " : "\xe2\x94\x82" RESET);
                }
                rc |= row.err || tui_lines_add(out, row.p, row.n) != 0;
                free(row.p);
            }
            if (rc == 0 && r < nrows && (r == 0 || any_wrapped)) {
                rc |= mid.err || tui_lines_add(out, mid.p, mid.n) != 0;
            }
        }
        if (rc == 0) {
            rc |= bot.err || tui_lines_add(out, bot.p, bot.n) != 0;
        }
        free(top.p);
        free(mid.p);
        free(bot.p);
    }
    for (size_t i = 0; i < ncells; i++) {
        free(cells[i].s);
        tui_lines_clear(&wrapped[i]);
    }
    free(cells);
    free(wrapped);
    free(row_h);
    return rc ? -1 : 0;
}

static int render_blocks(const span *L, size_t n, size_t w, const tui_md_opts *c, const char *base, int item_mode, int depth,
                         tui_lines *out) {
    md_tok *toks = NULL;
    size_t nt = tokenize(L, n, &toks);
    int rc = 0;
    if (depth > MAX_DEPTH) {
        free(toks);
        return 0;
    }
    for (size_t t = 0; t < nt && rc == 0; t++) {
        int type = toks[t].type, next = !item_mode && t + 1 < nt ? toks[t + 1].type : -1;
        size_t a = toks[t].a, b = toks[t].b;
        int gap = next >= 0 && next != T_SPACE;
        switch (type) {
        case T_SPACE: rc = tui_lines_add(out, "", 0) != 0 ? -1 : 0; continue;
        case T_PARA: rc = render_para(L, a, b, w, c, base, out); gap = gap && next != T_LIST; break;
        case T_HEAD: rc = render_heading(L[a], w, c, base, out); break;
        case T_CODE: rc = render_code(L, a, b, w, c->links, out); break;
        case T_LIST: rc = render_list(L, a, b, w, c, base, 0, out); gap = 0; break;
        case T_TABLE: rc = render_table(L, a, b, w, c, base, out); break;
        case T_QUOTE: rc = render_quote(L, a, b, w, c, base, depth, out); break;
        case T_HR: {
            md_sb h = {0};
            sb_puts(&h, tui_fg(TUI_T_MD_HR));
            for (size_t i = 0; i < (w < 80 ? w : 80); i++) {
                sb_puts(&h, "\xe2\x94\x80");
            }
            sb_puts(&h, RESET);
            rc = h.err || tui_lines_add(out, h.p, h.n) != 0 ? -1 : 0;
            free(h.p);
            break;
        }
        default: break;
        }
        if (rc == 0 && gap) {
            rc = tui_lines_add(out, "", 0) != 0 ? -1 : 0;
        }
    }
    free(toks);
    return rc;
}

/* The text with tabs as three spaces, split into lines. */
static int split(const char *text, size_t len, char **buf, span **lines, size_t *n) {
    size_t cap = 0, cnt = 0, out = 0;
    char *b = malloc(len * 3 + 1);
    span *v = NULL;
    size_t start = 0;
    if (!b) {
        return -1;
    }
    for (size_t i = 0; i < len; i++) {
        if (text[i] == '\t') {
            memcpy(b + out, "   ", 3);
            out += 3;
        } else if (text[i] != '\r') {
            b[out++] = text[i];
        }
    }
    b[out] = '\0';
    for (size_t i = 0; i <= out; i++) {
        if (i == out || b[i] == '\n') {
            if (cnt == cap) {
                span *g = realloc(v, (cap ? cap * 2 : 32) * sizeof *v);
                if (!g) {
                    free(v);
                    free(b);
                    return -1;
                }
                v = g;
                cap = cap ? cap * 2 : 32;
            }
            v[cnt++] = (span){b + start, i - start};
            start = i + 1;
        }
    }
    if (cnt > 0 && v[cnt - 1].n == 0 && out > 0 && b[out - 1] == '\n') {
        cnt--; /* a final newline ends the last line */
    }
    *buf = b;
    *lines = v;
    *n = cnt;
    return 0;
}

int tui_markdown(const char *text, size_t len, size_t cols, const tui_md_opts *o, tui_lines *out) {
    char *buf;
    span *L;
    size_t n;
    int rc;
    tui_md_opts def = {NULL, 0, 0};
    if (!o) {
        o = &def;
    }
    if (split(text, len, &buf, &L, &n) != 0) {
        return -1;
    }
    {
        tui_lines raw = {NULL, 0, 0};
        size_t width = cols ? cols : 1;
        rc = render_blocks(L, n, width, o, o->base ? o->base : "", 0, 0, &raw);
        /* Whatever is still too wide (a list marker wider than the room, say)
         * is broken hard: the screen takes only lines that fit. */
        for (size_t i = 0; rc == 0 && i < raw.n; i++) {
            if (tui_width(raw.lines[i], strlen(raw.lines[i])) <= width) {
                rc = tui_lines_add(out, raw.lines[i], strlen(raw.lines[i]));
            } else {
                rc = tui_wrap(raw.lines[i], strlen(raw.lines[i]), width, out);
            }
        }
        tui_lines_clear(&raw);
    }
    free(L);
    free(buf);
    return rc;
}

/* The complete line at pos (ending in a newline): its span, and the position after it; 0 when the
 * text there is unfinished. */
static size_t next_line(const char *s, size_t pos, span *l) {
    const char *nl = strchr(s + pos, '\n');
    if (!nl) {
        return 0;
    }
    *l = (span){s + pos, (size_t)(nl - (s + pos))};
    return (size_t)(nl - s) + 1;
}

/* Where the first finished block ends (see tui_markdown_block_len). *wait: the text so far ends in
 * a table that is still arriving, or in a line that may become its header. */
static size_t block_end(const char *s, int *wait) {
    size_t pos = 0, nxt;
    int in_fence = 0, seen = 0, last_pipe = 0;
    char fch = 0;
    size_t fcnt = 0;
    span l;
    *wait = 0;
    while (s[pos]) {
        char ch;
        size_t cnt, info;
        if (!(nxt = next_line(s, pos, &l))) {
            break;
        }
        last_pipe = 0;
        if (in_fence) {
            if (fence_close(l, fch, fcnt)) {
                in_fence = 0;
            }
        } else if (fence_open(l, &ch, &cnt, &info)) {
            in_fence = 1;
            fch = ch;
            fcnt = cnt;
            seen = 1;
        } else if (blank(l)) {
            if (seen) {
                return nxt;
            }
        } else {
            span pair[2];
            seen = 1;
            last_pipe = memchr(l.p, '|', l.n) != NULL;
            pair[0] = l;
            if (last_pipe && next_line(s, nxt, &pair[1]) && table_at(pair, 2, 0)) {
                size_t at = next_line(s, nxt, &pair[1]); /* past the delimiter row */
                for (;;) { /* the rows: a table ends at the first line that is not one */
                    span row;
                    size_t after = at < strlen(s) ? next_line(s, at, &row) : 0;
                    if (!after) {
                        *wait = 1;
                        return 0;
                    }
                    if (blank(row)) {
                        return after;
                    }
                    if (!memchr(row.p, '|', row.n)) {
                        return at;
                    }
                    at = after;
                }
            }
        }
        pos = nxt;
    }
    *wait = !in_fence && last_pipe && !strchr(s + pos, '\n');
    return 0;
}

size_t tui_markdown_block_len(const char *s) {
    int wait;
    return block_end(s, &wait);
}

int tui_markdown_table_open(const char *s) {
    int wait;
    return block_end(s, &wait) == 0 && wait;
}

int tui_markdown_line(const char *line, size_t len, int *fence, size_t cols, const tui_md_opts *o, tui_lines *out) {
    span l = {line, len};
    char ch;
    size_t cnt, info;
    md_sb t = {0};
    int rc;
    if (*fence) {
        if (fence_close(l, '`', 3) || fence_close(l, '~', 3)) {
            *fence = 0;
            sb_puts(&t, tui_fg(TUI_T_MD_CODE_BLOCK_BORDER));
            sb_puts(&t, "```" RESET);
        } else {
            sb_puts(&t, "  ");
            sb_puts(&t, tui_fg(TUI_T_MD_CODE_BLOCK));
            md_sb_add(&t, line, len);
            sb_puts(&t, RESET);
        }
        rc = add_text(out, &t, cols, o && o->links);
        free(t.p);
        return rc;
    }
    if (fence_open(l, &ch, &cnt, &info)) {
        size_t s = info;
        *fence = 1;
        while (s < len && line[s] == ' ') {
            s++;
        }
        sb_puts(&t, tui_fg(TUI_T_MD_CODE_BLOCK_BORDER));
        sb_puts(&t, "```");
        md_sb_add(&t, line + s, len - s);
        sb_puts(&t, RESET);
        rc = add_text(out, &t, cols, 0);
        free(t.p);
        return rc;
    }
    return tui_markdown(line, len, cols, o, out);
}

int tui_user_message_lines(const char *text, size_t cols, int links, tui_lines *out) {
    const char *bg = tui_bg(TUI_T_USER_MESSAGE_BG);
    char base[96];
    tui_md_opts o = {base, links, 1};
    (void)snprintf(base, sizeof base, "%s%s", bg, tui_fg(TUI_T_USER_MESSAGE_TEXT));
    tui_lines tmp = {NULL, 0, 0};
    size_t inner = cols > 2 ? cols - 2 : 1;
    int rc = tui_markdown(text, strlen(text), inner, &o, &tmp);
    md_sb row = {0};
    sb_puts(&row, bg);
    for (size_t q = 0; q < cols; q++) {
        sb_puts(&row, " ");
    }
    sb_puts(&row, RESET);
    if (rc == 0 && !row.err) {
        rc = tui_lines_add(out, row.p, row.n); /* the blank row above */
    }
    for (size_t i = 0; rc == 0 && i < tmp.n; i++) {
        size_t w = tui_width(tmp.lines[i], strlen(tmp.lines[i]));
        md_sb line = {0};
        sb_puts(&line, base);
        sb_puts(&line, " ");
        sb_puts(&line, tmp.lines[i]);
        sb_puts(&line, base);
        for (size_t q = w; q < inner; q++) {
            sb_puts(&line, " ");
        }
        sb_puts(&line, " " RESET);
        rc = line.err ? -1 : tui_lines_add(out, line.p, line.n);
        free(line.p);
    }
    if (rc == 0 && !row.err) {
        rc = tui_lines_add(out, row.p, row.n); /* and below */
    }
    free(row.p);
    tui_lines_clear(&tmp);
    return rc;
}

/* ---- hyperlinks -------------------------------------------------------- */

static int links_on;
static char *links_base;

void tui_links_set(int on, const char *base) {
    char *b = base ? strdup(base) : NULL;
    links_on = on;
    free(links_base);
    links_base = b;
}

int tui_links_on(void) { return links_on; }

/* tmux's version ("3.4", "3.5a", "next-3.6") is at least 3.4. */
static int tmux_passes_links(const char *v) {
    long major, minor = 0;
    char *e;
    if (!v) {
        return 0;
    }
    if (strncmp(v, "next-", 5) == 0) {
        v += 5;
    }
    major = strtol(v, &e, 10);
    if (e == v) {
        return 0;
    }
    if (*e == '.') {
        minor = strtol(e + 1, NULL, 10);
    }
    return major > 3 || (major == 3 && minor >= 4);
}

int tui_hyperlinks_supported(const char *mode) {
    const char *tp = getenv("TERM_PROGRAM"), *term = getenv("TERM");
    if (mode && strcmp(mode, "on") == 0) {
        return TUI_LINKS_DRAWN;
    }
    if (mode && strcmp(mode, "off") == 0) {
        return TUI_LINKS_OFF;
    }
    if (!term || !*term || strcmp(term, "dumb") == 0 || strcmp(term, "linux") == 0) {
        return TUI_LINKS_OFF;
    }
    if (getenv("TMUX")) { /* tmux sets TERM_PROGRAM=tmux and its version in each pane */
        return tp && strcmp(tp, "tmux") == 0 && tmux_passes_links(getenv("TERM_PROGRAM_VERSION")) ? TUI_LINKS_DRAWN
                                                                                                   : TUI_LINKS_OFF;
    }
    if (getenv("STY") || strncmp(term, "screen", 6) == 0) {
        return TUI_LINKS_OFF;
    }
    /* Terminal 2.15 (macOS 26) swallows OSC 8 and opens only a URL it sees, on Cmd-double-click */
    return tp && strcmp(tp, "Apple_Terminal") == 0 ? TUI_LINKS_TEXT : TUI_LINKS_DRAWN;
}

static int url_scheme(const char *s, size_t n) {
    size_t i = 0;
    if (n >= 7 && strncmp(s, "mailto:", 7) == 0) {
        return 1;
    }
    if (n == 0 || !isalpha((unsigned char)s[0])) {
        return 0;
    }
    while (i < n && (isalnum((unsigned char)s[i]) || s[i] == '+' || s[i] == '.' || s[i] == '-')) {
        i++;
    }
    return i + 3 <= n && memcmp(s + i, "://", 3) == 0;
}

/* The length of p[0..n) without a trailing :LINE, :LINE:COL or :A-B. */
static size_t strip_line(const char *p, size_t n) {
    for (int k = 0; k < 2; k++) {
        size_t e = n;
        while (e > 0 && isdigit((unsigned char)p[e - 1])) {
            e--;
        }
        if (e < n && e > 1 && (p[e - 1] == '-' || p[e - 1] == ',')) {
            size_t f = e - 1;
            while (f > 0 && isdigit((unsigned char)p[f - 1])) {
                f--;
            }
            e = f < e - 1 ? f : e;
        }
        if (e == n || e < 2 || p[e - 1] != ':' || !isdigit((unsigned char)p[e])) {
            break;
        }
        n = e - 1;
    }
    return n;
}

static int sb_putc(md_sb *o, char c) { return md_sb_add(o, &c, 1), o->err ? -1 : 0; }

/* Appends path[0..n) to o with its . and .. segments folded; o holds an
 * absolute path ("/..."). */
static void path_join(md_sb *o, const char *path, size_t n) {
    size_t i = 0;
    while (i < n) {
        size_t j = i;
        while (j < n && path[j] != '/') {
            j++;
        }
        if (j - i == 0 || (j - i == 1 && path[i] == '.')) {
            /* nothing */
        } else if (j - i == 2 && path[i] == '.' && path[i + 1] == '.') {
            while (o->n > 1 && o->p[o->n - 1] != '/') {
                o->n--;
            }
            if (o->n > 1) {
                o->n--;
            }
        } else {
            if (o->n == 0 || o->p[o->n - 1] != '/') {
                (void)sb_putc(o, '/');
            }
            md_sb_add(o, path + i, j - i);
        }
        i = j + 1;
    }
    if (o->n == 0) {
        (void)sb_putc(o, '/');
    }
}

/* The absolute path dest[0..n) names (its :LINE and #fragment dropped), or
 * NULL. malloc'd. */
static char *link_path(const char *dest, size_t n) {
    md_sb o = {0};
    const char *hash = memchr(dest, '#', n), *home;
    if (hash) {
        n = (size_t)(hash - dest);
    }
    n = strip_line(dest, n);
    if (n == 0) {
        return NULL;
    }
    if (dest[0] == '/') {
        sb_puts(&o, "/");
    } else if (dest[0] == '~' && (n == 1 || dest[1] == '/') && (home = getenv("HOME")) && *home == '/') {
        path_join(&o, home, strlen(home));
        dest++, n--;
    } else {
        char cwd[4096];
        const char *base = links_base && *links_base == '/' ? links_base : getcwd(cwd, sizeof cwd);
        if (!base) {
            return NULL;
        }
        path_join(&o, base, strlen(base));
    }
    path_join(&o, dest, n);
    (void)sb_putc(&o, '\0');
    if (o.err) {
        free(o.p);
        return NULL;
    }
    return o.p;
}

char *tui_link_url(const char *dest, size_t n) {
    md_sb o = {0};
    char *path;
    while (n > 0 && (unsigned char)dest[n - 1] <= 0x20) {
        n--;
    }
    while (n > 0 && (unsigned char)*dest <= 0x20) {
        dest++, n--;
    }
    if (n == 0 || dest[0] == '#') {
        return NULL;
    }
    if (url_scheme(dest, n)) {
        md_sb_add(&o, dest, n);
    } else {
        static const char hex[] = "0123456789ABCDEF";
        if (!(path = link_path(dest, n))) {
            return NULL;
        }
        /* An empty host: Ghostty refuses a file URL that names one other than
         * localhost, and other terminals take this form too. */
        sb_puts(&o, "file://");
        for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
            if (isalnum(*p) || strchr("/-._~", *p)) {
                (void)sb_putc(&o, (char)*p);
            } else {
                char e[3] = {'%', hex[*p >> 4], hex[*p & 15]};
                md_sb_add(&o, e, 3);
            }
        }
        free(path);
    }
    (void)sb_putc(&o, '\0');
    if (o.err) {
        free(o.p);
        return NULL;
    }
    return o.p;
}

char *tui_link_open(const char *url, size_t n) {
    uint32_t h = 2166136261u;
    char id[32];
    md_sb o = {0};
    for (size_t i = 0; i < n; i++) {
        h = (h ^ (unsigned char)url[i]) * 16777619u;
    }
    (void)snprintf(id, sizeof id, ESC "]8;id=pic%08x;", (unsigned)h);
    sb_puts(&o, id);
    for (size_t i = 0; i < n; i++) { /* a control byte would end the OSC early */
        if ((unsigned char)url[i] > 0x20 && (unsigned char)url[i] != 0x7f) {
            (void)sb_putc(&o, url[i]);
        }
    }
    sb_puts(&o, ESC "\\");
    (void)sb_putc(&o, '\0');
    if (o.err) {
        free(o.p);
        return NULL;
    }
    return o.p;
}

int tui_link_safe(const char *url) {
    static const char *const unsafe[] = {"action", "app", "applescript", "bash", "class", "command", "csh", "desktop", "fish",
                                         "inetloc", "jar", "js", "ksh", "mobileconfig", "mpkg", "pkg", "pl", "py", "rb",
                                         "scpt", "sh", "terminal", "tool", "url", "webloc", "workflow", "zsh"};
    md_sb o = {0};
    struct stat st;
    const char *p, *dot, *slash;
    int ok;
    if (strncmp(url, "https://", 8) == 0 || strncmp(url, "http://", 7) == 0 || strncmp(url, "mailto:", 7) == 0) {
        return strlen(url) > (url[4] == 's' ? 8u : 7u);
    }
    if (strncmp(url, "file:///", 8) != 0 || strpbrk(url, "?#")) {
        return 0;
    }
    for (p = url + 7; *p; p++) {
        int hi, lo;
        if (*p != '%') {
            (void)sb_putc(&o, *p);
            continue;
        }
        hi = isxdigit((unsigned char)p[1]) ? (isdigit((unsigned char)p[1]) ? p[1] - '0' : (tolower((unsigned char)p[1]) - 'a' + 10)) : -1;
        lo = hi >= 0 && isxdigit((unsigned char)p[2]) ? (isdigit((unsigned char)p[2]) ? p[2] - '0' : (tolower((unsigned char)p[2]) - 'a' + 10)) : -1;
        if (lo < 0 || (hi == 0 && lo == 0)) {
            free(o.p);
            return 0;
        }
        (void)sb_putc(&o, (char)(hi * 16 + lo));
        p += 2;
    }
    (void)sb_putc(&o, '\0');
    ok = !o.err && stat(o.p, &st) == 0 && (S_ISDIR(st.st_mode) || (S_ISREG(st.st_mode) && !(st.st_mode & 0111)));
    slash = o.p ? strrchr(o.p, '/') : NULL;
    dot = slash ? strrchr(slash + 1, '.') : NULL;
    for (size_t k = 0; ok && dot && k < sizeof unsafe / sizeof unsafe[0]; k++) {
        ok = strcasecmp(dot + 1, unsafe[k]) != 0; /* what Ghostty refuses too: a name the opener would run */
    }
    free(o.p);
    return ok;
}

/* The link a token s[0..n) holds: [*a, *b) and its URL (malloc'd), or NULL. */
static char *token_link(const char *s, size_t n, size_t *a, size_t *b) {
    static const char lead[] = "([{<\"'`*", trail[] = ".,;:!?)]}>\"'`*";
    size_t i = 0, e = n;
    for (size_t p = 0; p + 7 <= n; p++) {
        size_t sl = p + 8 <= n && strncmp(s + p, "https://", 8) == 0 ? 8 : strncmp(s + p, "http://", 7) == 0 ? 7 : 0;
        if (sl && (p == 0 || !isalnum((unsigned char)s[p - 1]))) {
            size_t open = 0, close = 0;
            for (size_t k = p; k < e; k++) {
                open += s[k] == '(';
                close += s[k] == ')';
            }
            while (e > p && strchr(trail, s[e - 1])) {
                if (s[e - 1] == ')' && open >= close) {
                    break; /* a balanced parenthesis is part of the URL */
                }
                close -= s[e - 1] == ')';
                e--;
            }
            if (e <= p + sl) {
                return NULL;
            }
            *a = p, *b = e;
            return tui_link_url(s + p, e - p);
        }
    }
    while (i < e && strchr(lead, s[i])) {
        i++;
    }
    while (e > i && strchr(trail, s[e - 1])) {
        e--;
    }
    if (e - i < 2 || e - i > 1024 || s[i] == '-') {
        return NULL;
    }
    {
        int alnum = 0, sep = 0;
        struct stat st;
        char *path, *url;
        for (size_t k = i; k < e; k++) {
            unsigned char c = (unsigned char)s[k];
            if (!(isalnum(c) || c >= 0x80 || strchr("._~/+@%=,:#-", c))) {
                return NULL;
            }
            alnum |= isalnum(c) != 0;
            sep |= c == '/' || c == '.';
        }
        if (!alnum || !sep || url_scheme(s + i, e - i) || !(path = link_path(s + i, e - i))) {
            return NULL;
        }
        url = stat(path, &st) == 0 && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)) ? tui_link_url(s + i, e - i) : NULL;
        free(path);
        *a = i, *b = e;
        return url;
    }
}

char *tui_linkify(const char *s, size_t n, size_t *outn) {
    md_sb o = {0};
    size_t i = 0, done = 0;
    int in_link = 0, changed = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c == 0x1b) {
            size_t e = i + 1;
            if (e < n && s[e] == ']') {
                while (e < n && s[e] != '\a' && !(s[e] == 0x1b && e + 1 < n && s[e + 1] == '\\')) {
                    e++;
                }
                if (i + 4 < n && memcmp(s + i + 1, "]8;", 3) == 0) {
                    const char *semi = memchr(s + i + 4, ';', e - (i + 4));
                    in_link = semi && (size_t)(semi - s) + 1 < e;
                }
                e += e < n ? (s[e] == '\a' ? 1 : 2) : 0;
            } else if (e < n && s[e] == '[') {
                while (++e < n && !((unsigned char)s[e] >= 0x40 && (unsigned char)s[e] <= 0x7e)) {
                }
                e += e < n;
            } else {
                e += e < n;
            }
            i = e > n ? n : e;
            continue;
        }
        if (c <= 0x20 || c == 0x7f) {
            i++;
            continue;
        }
        {
            size_t j = i, a, b;
            char *url;
            while (j < n && (unsigned char)s[j] > 0x20 && s[j] != 0x7f && s[j] != 0x1b) {
                j++;
            }
            if (!in_link && (url = token_link(s + i, j - i, &a, &b))) {
                char *open = tui_link_open(url, strlen(url));
                md_sb_add(&o, s + done, i + a - done);
                if (open) {
                    sb_puts(&o, open);
                }
                md_sb_add(&o, s + i + a, b - a);
                if (open) {
                    sb_puts(&o, ESC "]8;;" ESC "\\");
                }
                done = i + b;
                changed |= open != NULL;
                free(open);
                free(url);
            }
            i = j;
        }
    }
    if (!changed || o.err) {
        free(o.p);
        return NULL;
    }
    md_sb_add(&o, s + done, n - done);
    *outn = o.n;
    (void)sb_putc(&o, '\0');
    if (o.err) {
        free(o.p);
        return NULL;
    }
    return o.p;
}
