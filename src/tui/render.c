/* Inline differential renderer; see render.h.
 *
 * Model: the live area is rows 0..nprev-1 below the point where it started.
 * at_row is the row the terminal cursor is on (column unknown, so every
 * cursor placement starts with "\r"). Each call builds its whole output in
 * memory and writes it once, wrapped in synchronized output. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include "tui/render.h"

#include "tui/image.h"
#include "tui/term.h"
#include "tui/theme.h"
#include "tui/viewport.h"
#include "tui/width.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SYNC_ON "\x1b[?2026h"
#define SYNC_OFF "\x1b[?2026l"
#define CURSOR_HIDE "\x1b[?25l"
#define CURSOR_SHOW "\x1b[?25h"
#define CLEAR_DOWN "\x1b[J"

struct tui_render {
    int fd;
    char **prev; /* the live area as last drawn (clipped to the rows) */
    size_t nprev;
    size_t at_row;   /* terminal cursor row within the live area */
    int crow, ccol;  /* where the cursor should be (crow < 0: hidden) */
    int invalid;     /* redraw everything next time */
    char *out;       /* output being built */
    size_t out_n, out_cap;
    int oom;
    int hide_links;  /* drop OSC 8 from the output (tui_render_hide_links) */
    tui_lines hist;  /* every committed line, as given */
    /* fullscreen */
    int full;
    int cols, rows;
    int bar, exit_transcript;
    long bar_until;      /* auto: the scrollbar shows until then (ms) */
    tui_lines view;      /* hist laid out for view_cols */
    size_t view_cols;    /* 0: lay everything out again */
    size_t view_from;    /* hist lines laid out so far */
    tui_lines body;      /* the live end of the transcript, laid out */
    tui_lines dock;      /* as last drawn */
    int dcrow, dccol;    /* the cursor in the dock (dcrow < 0: hidden) */
    size_t vh;           /* viewport rows as last drawn */
    tui_scroll sc;
    tui_selection sel;
    int selecting;       /* the button is down */
    char **screen;       /* each row as last written */
    size_t nscreen;
    int repaint;         /* clear and write every row next time */
    /* transcript search (Pi's tui.altScreen.search*) */
    struct {
        int on;
        char q[512];     /* the query as typed */
        size_t cur;      /* cursor byte offset in q */
        tui_found f;     /* its matches in the transcript as of sig */
        int valid;       /* f matches q and sig */
        uint64_t sig;
        long sel;        /* the current match, -1: none */
        size_t key[4];   /* its tui_hit_key, to find it again when the text changes */
        int has_key;
        size_t anchor;   /* a new query selects the first match from this row */
        int mode;        /* TUI_PICK_*: how the next refresh selects */
        char prev[32], next[32]; /* the keys shown in the box */
        size_t box_x, box_w, box_h;
        tui_search_hit_cols hits;
    } sr;
    /* a box over the viewport (tui_render_box): its lines, width and cursor */
    tui_lines box;
    size_t box_w;
    int box_crow, box_ccol;
    /* image graphics state (Kitty & iTerm2 placement cleanup & redraw tracking) */
    int kitty_ever;
    int kitty_on_screen;
    unsigned kitty_sent[64]; /* Kitty image IDs already transmitted in the current screen */
    size_t nkitty_sent;
    size_t prev_top;
    int prev_bar;
    tui_scrollbar prev_g;
    unsigned char *prev_iterm2; /* per-row: 1 when row y was covered by a visible iTerm2 image */
};

static void kitty_sent_clear(tui_render *r)
{
    r->nkitty_sent = 0;
}

static int kitty_sent_has(const tui_render *r, unsigned id)
{
    if (!id)
        return 0;
    for (size_t i = 0; i < r->nkitty_sent; i++)
        if (r->kitty_sent[i] == id)
            return 1;
    return 0;
}

static void kitty_sent_add(tui_render *r, unsigned id)
{
    if (!id || kitty_sent_has(r, id))
        return;
    if (r->nkitty_sent == sizeof r->kitty_sent / sizeof *r->kitty_sent) {
        memmove(r->kitty_sent, r->kitty_sent + 1, (r->nkitty_sent - 1) * sizeof *r->kitty_sent);
        r->nkitty_sent--;
    }
    r->kitty_sent[r->nkitty_sent++] = id;
}

static void out_raw(tui_render *r, const char *s, size_t n)
{
    if (r->oom)
        return;
    if (r->out_n + n > r->out_cap) {
        size_t cap = r->out_cap ? r->out_cap : 256;
        while (cap < r->out_n + n)
            cap *= 2;
        char *p = realloc(r->out, cap);
        if (!p) {
            r->oom = 1;
            return;
        }
        r->out = p, r->out_cap = cap;
    }
    memcpy(r->out + r->out_n, s, n);
    r->out_n += n;
}

/* s[0..n) to the output, stripping internal image metadata markers and
 * (when hide_links is set) OSC 8 hyperlink sequences. Also records whether
 * any Kitty graphics transmit sequence was emitted so teardown can clean up. */
static void out_add(tui_render *r, const char *s, size_t n)
{
    const char *e = s + n, *p = s, *q;
    if (!memchr(s, 0x1b, n)) {
        out_raw(r, s, n);
        return;
    }
    while ((q = memchr(p, 0x1b, (size_t)(e - p))) != NULL) {
        if (e - q >= 7 && memcmp(q, "\x1b_Pimg:", 7) == 0) {
            out_raw(r, p, (size_t)(q - p));
            for (p = q + 7; p < e && !(*p == 0x1b && p + 1 < e && p[1] == '\\'); p++)
                ;
            p = p == e ? e : p + 2;
            continue;
        }
        if (r->hide_links && e - q >= 4 && memcmp(q, "\x1b]8;", 4) == 0) {
            out_raw(r, p, (size_t)(q - p));
            for (p = q + 4; p < e && *p != 0x07 && !(*p == 0x1b && p + 1 < e && p[1] == '\\'); p++)
                ;
            p = p == e ? e : p + (*p == 0x07 ? 1 : 2);
            continue;
        }
        if (e - q >= 3 && memcmp(q, "\x1b_G", 3) == 0) {
            if (!(e - q >= 6 && memcmp(q, "\x1b_Ga=d", 6) == 0))
                r->kitty_ever = 1;
            out_raw(r, p, (size_t)(q + 3 - p));
            p = q + 3;
            continue;
        }
        out_raw(r, p, (size_t)(q + 1 - p));
        p = q + 1;
    }
    out_raw(r, p, (size_t)(e - p));
}

static void out_str(tui_render *r, const char *s)
{
    out_add(r, s, strlen(s));
}

static void out_csi(tui_render *r, size_t n, char fin)
{
    char b[32];
    int len = snprintf(b, sizeof b, "\x1b[%zu%c", n, fin);
    out_add(r, b, (size_t)len);
}

/* Moves the cursor between rows of the live area. */
static void move_rows(tui_render *r, size_t from, size_t to)
{
    if (to < from)
        out_csi(r, from - to, 'A');
    else if (to > from)
        out_csi(r, to - from, 'B');
}

/* Writes the buffer out (sync-wrapped by the caller); 0 or -1. */
static int out_flush(tui_render *r)
{
    int rc = r->oom ? -1 : 0;
    size_t off = 0;
    while (rc == 0 && off < r->out_n) {
        ssize_t w = write(r->fd, r->out + off, r->out_n - off);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            rc = -1;
        } else {
            off += (size_t)w;
        }
    }
    r->out_n = 0;
    r->oom = 0;
    return rc;
}

/* Puts the cursor where r->crow/ccol say, from end_row, and shows or leaves
 * it hidden; closes the synchronized update. */
static void finish_frame(tui_render *r, size_t end_row)
{
    if (r->crow >= 0 && (size_t)r->crow < r->nprev) {
        move_rows(r, end_row, (size_t)r->crow);
        out_str(r, "\r");
        if (r->ccol > 0)
            out_csi(r, (size_t)r->ccol + 1, 'G');
        out_str(r, CURSOR_SHOW);
        r->at_row = (size_t)r->crow;
    } else {
        r->at_row = end_row;
        if (r->nprev == 0)
            out_str(r, CURSOR_SHOW); /* no live area: nothing to hide for */
    }
    out_str(r, SYNC_OFF);
}

static void free_prev(tui_render *r)
{
    for (size_t i = 0; i < r->nprev; i++)
        free(r->prev[i]);
    free(r->prev);
    r->prev = NULL;
    r->nprev = 0;
}

tui_render *tui_render_new(int fd)
{
    tui_render *r = calloc(1, sizeof *r);
    if (r)
        r->fd = fd;
    return r;
}

static void free_screen(tui_render *r);

void tui_render_free(tui_render *r)
{
    if (!r)
        return;
    free_prev(r);
    free_screen(r);
    tui_lines_clear(&r->hist);
    tui_lines_clear(&r->view);
    tui_lines_clear(&r->body);
    tui_lines_clear(&r->dock);
    tui_lines_clear(&r->box);
    tui_found_free(&r->sr.f);
    free(r->out);
    free(r);
}

static int row_wraps(const char *line)
{
    size_t n = strlen(line), m = sizeof TUI_ROW_WRAPS - 1;
    return n >= m && memcmp(line + n - m, TUI_ROW_WRAPS, m) == 0;
}

/* Writes lines[from..n) separated by "\r\n"; the cursor ends on row n-1. A row that wraps
 * (TUI_ROW_WRAPS) has no break after it: the terminal wraps into the next row itself. */
static void write_lines(tui_render *r, const char *const *lines, size_t from, size_t n)
{
    for (size_t i = from; i < n; i++) {
        if (i > from && !row_wraps(lines[i - 1]))
            out_str(r, "\r\n");
        out_str(r, lines[i]);
    }
}

int tui_render_draw(tui_render *r, const char *const *lines, size_t n, int crow, int ccol, int rows)
{
    size_t max = rows > 1 ? (size_t)rows - 1 : 1;
    if (n > max) {
        size_t skip = n - max;
        lines += skip;
        n = max;
        crow = crow >= 0 && (size_t)crow >= skip ? crow - (int)skip : -1;
    }

    /* First row that differs from the last draw. */
    size_t d = 0, common = r->nprev < n ? r->nprev : n;
    if (!r->invalid)
        while (d < common && strcmp(r->prev[d], lines[d]) == 0)
            d++;
    while (d > 0 && d < n && row_wraps(lines[d - 1]))
        d--; /* a wrapped row and the rows it runs into are written together */

    out_str(r, SYNC_ON);
    out_str(r, CURSOR_HIDE);
    size_t end_row = r->at_row;
    if (r->nprev == 0) {
        write_lines(r, lines, 0, n); /* starts where the cursor is */
        end_row = n ? n - 1 : 0;
    } else if (!r->invalid && d == r->nprev && d == n) {
        /* identical: only the cursor may move */
    } else if (!r->invalid && d == r->nprev) {
        /* Append: below the last line. */
        move_rows(r, r->at_row, r->nprev - 1);
        out_str(r, "\r\n");
        write_lines(r, lines, d, n);
        end_row = n - 1;
    } else if (d == n) {
        /* Shrink: clear from the first removed row, then back onto the last. */
        move_rows(r, r->at_row, n);
        out_str(r, "\r" CLEAR_DOWN);
        if (n > 0) {
            out_csi(r, 1, 'A');
            end_row = n - 1;
        } else {
            end_row = 0;
        }
    } else {
        move_rows(r, r->at_row, d);
        out_str(r, "\r" CLEAR_DOWN);
        write_lines(r, lines, d, n);
        end_row = n - 1;
    }

    {
        /* Remember what is on screen. */
        char **copy = n ? calloc(n, sizeof *copy) : NULL;
        if (n && !copy)
            return -1;
        for (size_t i = 0; i < n; i++) {
            copy[i] = strdup(lines[i]);
            if (!copy[i]) {
                for (size_t j = 0; j < i; j++)
                    free(copy[j]);
                free(copy);
                return -1;
            }
        }
        free_prev(r);
        r->prev = copy;
        r->nprev = n;
    }
    r->invalid = 0;
    r->crow = crow;
    r->ccol = ccol;
    finish_frame(r, end_row);
    return out_flush(r);
}

int tui_render_commit(tui_render *r, const char *const *lines, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (tui_lines_add(&r->hist, lines[i], strlen(lines[i])) != 0)
            return -1;
    if (r->full)
        return 0; /* the next draw shows them */
    out_str(r, SYNC_ON);
    out_str(r, CURSOR_HIDE);
    if (r->nprev > 0) {
        move_rows(r, r->at_row, 0);
        out_str(r, "\r" CLEAR_DOWN);
    }
    for (size_t i = 0; i < n; i++) {
        out_str(r, lines[i]);
        out_str(r, "\r\n");
    }
    if (r->invalid) {
        /* The old lines were laid out for another width: leave them off
         * screen; the next draw rewrites the live area from scratch. */
        free_prev(r);
        r->at_row = 0;
        out_str(r, CURSOR_SHOW SYNC_OFF);
        return out_flush(r);
    }
    size_t end_row = 0;
    if (r->nprev > 0) {
        write_lines(r, (const char *const *)r->prev, 0, r->nprev);
        end_row = r->nprev - 1;
    }
    finish_frame(r, end_row);
    return out_flush(r);
}

int tui_render_replace(tui_render *r, const char *const *lines, size_t n)
{
    tui_lines_clear(&r->hist);
    for (size_t i = 0; i < n; i++)
        if (tui_lines_add(&r->hist, lines[i], strlen(lines[i])) != 0)
            return -1;
    tui_lines_clear(&r->view);
    r->view_cols = 0;
    r->view_from = 0;
    r->sel.on = 0;
    r->selecting = 0;
    r->sr.valid = 0; /* an open search finds its matches again */
    if (r->full) {
        r->repaint = 1;
        kitty_sent_clear(r);
        if (r->kitty_ever) {
            out_str(r, SYNC_ON);
            out_str(r, tui_image_kitty_delete_all());
            out_str(r, SYNC_OFF);
            r->kitty_on_screen = 0;
            return out_flush(r);
        }
        return 0; /* the next draw lays them out */
    }
    out_str(r, SYNC_ON);
    out_str(r, CURSOR_HIDE);
    kitty_sent_clear(r);
    if (r->kitty_ever)
        out_str(r, tui_image_kitty_delete_all());
    out_str(r, "\x1b[2J\x1b[H\x1b[3J"); /* Pi's full redraw: screen, home, scrollback */
    for (size_t i = 0; i < n; i++) {
        out_str(r, lines[i]);
        out_str(r, "\r\n");
    }
    free_prev(r);
    r->at_row = 0;
    r->crow = -1;
    r->invalid = 0;
    out_str(r, CURSOR_SHOW SYNC_OFF);
    return out_flush(r);
}

void tui_render_invalidate(tui_render *r)
{
    r->invalid = 1;
    r->repaint = 1;
}

static int leave(tui_render *r, int print, int with_dock);

int tui_render_finish(tui_render *r)
{
    if (r->full)
        return leave(r, r->exit_transcript, 1);
    if (r->nprev > 0) {
        move_rows(r, r->at_row, r->nprev - 1);
        out_str(r, "\r\n");
    }
    if (r->kitty_ever) {
        out_str(r, tui_image_kitty_delete_all());
        r->kitty_on_screen = 0;
    }
    kitty_sent_clear(r);
    out_str(r, CURSOR_SHOW);
    free_prev(r);
    r->at_row = 0;
    r->crow = -1;
    return out_flush(r);
}

/* ---- fullscreen ---------------------------------------------------------- */

/* A row is written over what is there and then cleared to its end (after a
 * reset, so the erase takes the default background), never cleared first: a
 * terminal that draws as bytes arrive, with no synchronized output, then never
 * shows the row blank. A row as wide as the screen gets no erase: the cursor
 * stays on its last column, which the erase would take. */
#define ROW_END "\x1b[0m"
#define ROW_CLEAR "\x1b[K"
/* Pi's scrollbar: a dim track, a lighter thumb (ScrollView's default styles). */
/* Pi's scrollToEndIndicator, on its selected-row background. */
/* The jump button: a reversed " \u2193 " at the right of the viewport's last row (a chat app's scroll-to-bottom
 * button; no circle glyph is safe in every Mac font). Its keys are in /hotkeys, not on it. */
#define JUMP_BUTTON " \xe2\x86\x93 "
#define JUMP_W 3
#define JUMP_MARGIN 1
#define JUMP_STYLE "\x1b[7m"
/* ScrollView's scrollbarHideDelayMs. */
#define BAR_SHOW_MS 1000

static long clock_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void free_screen(tui_render *r)
{
    for (size_t i = 0; i < r->nscreen; i++)
        free(r->screen[i]);
    free(r->screen);
    r->screen = NULL;
    free(r->prev_iterm2);
    r->prev_iterm2 = NULL;
    r->nscreen = 0;
}

/* The transcript's width: a column less while the scrollbar always shows
 * (Pi's ScrollView renders its child narrower then). */
static size_t content_cols(const tui_render *r)
{
    size_t c = r->cols > 0 ? (size_t)r->cols : 1;
    return r->bar == TUI_BAR_ALWAYS && c > 1 ? c - 1 : c;
}

size_t tui_render_content_cols(const tui_render *r)
{
    if (!r)
        return 1;
    if (!r->full)
        return r->cols > 0 ? (size_t)r->cols : 1;
    return content_cols(r);
}

/* Lays out the lines committed since, or all of them again at a new width. */
static int sync_view(tui_render *r)
{
    size_t cols = content_cols(r);
    if (r->view_cols != cols) {
        tui_lines_clear(&r->view);
        r->view_cols = cols;
        r->view_from = 0;
        r->sel.on = 0;
        r->selecting = 0;
    }
    for (; r->view_from < r->hist.n; r->view_from++)
        if (tui_line_layout(r->hist.lines[r->view_from], cols, &r->view) != 0)
            return -1;
    return 0;
}

static const char *content_at(void *ctx, size_t i)
{
    const tui_render *r = ctx;
    if (i < r->view.n)
        return r->view.lines[i];
    i -= r->view.n;
    return i < r->body.n ? r->body.lines[i] : "";
}

/* Rows of the dock shown, and how many of its first lines are cut off: the
 * viewport keeps at least one row. */
static size_t dock_rows(const tui_render *r, size_t *skip)
{
    size_t rows = r->rows > 0 ? (size_t)r->rows : 1, shown = r->dock.n < rows ? r->dock.n : rows - 1;
    *skip = r->dock.n - shown;
    return shown;
}

static int bar_visible(const tui_render *r)
{
    if (r->bar == TUI_BAR_ALWAYS)
        return 1;
    return r->bar == TUI_BAR_AUTO && r->sc.content > r->sc.height && clock_ms() < r->bar_until;
}

/* Pi's match styles: the others underlined on searchMatchBg/searchMatchText, the current one bold and reversed. */
static char *match_line(const tui_render *r, const char *line, size_t i)
{
    tui_span sp[64];
    size_t n;
    char *cur;
    if (!r->sr.on || r->sr.sel < 0 || r->sr.f.nhits == 0)
        return NULL;
    n = tui_found_row(&r->sr.f, r->sr.sel, i, sp, sizeof sp / sizeof *sp);
    if (n == 0)
        return NULL;
    cur = strdup(line);
    for (size_t k = n; cur && k-- > 0;) {
        char open[160], *next;
        const char *close = sp[k].current ? "\x1b[39m\x1b[49m\x1b[27m\x1b[22m" : "\x1b[39m\x1b[49m\x1b[24m";
        (void)snprintf(open, sizeof open, "%s%s%s", sp[k].current ? "\x1b[1m\x1b[7m" : "\x1b[4m",
                       tui_bg(TUI_T_SEARCH_MATCH_BG), tui_fg(TUI_T_SEARCH_MATCH_TEXT));
        next = tui_line_style(cur, sp[k].c0, sp[k].c1, open, close);
        free(cur);
        cur = next;
    }
    return cur;
}

/* 1 when the multi-row image block containing transcript row IDX lies wholly
 * inside the visible viewport [r->sc.top, r->sc.top + h) (avoiding the jump
 * button row) and does not vertically overlap an active overlay or search box. */
static int image_block_visible(const tui_render *r, size_t idx, const tui_image_meta *m, size_t h, size_t rows,
                               int has_jump, size_t box_top)
{
    size_t bstart, bend, eff_end, y0, y1;
    if ((size_t)m->offset > idx)
        return 0;
    bstart = idx - (size_t)m->offset;
    bend = bstart + (size_t)m->rows;
    eff_end = r->sc.top + (has_jump && h > 0 ? h - 1 : h);
    if (bstart < r->sc.top || bend > eff_end)
        return 0;
    y0 = bstart - r->sc.top;
    y1 = bend - r->sc.top;
    if (r->box.n > 0 && y0 < box_top + r->box.n && y1 > box_top)
        return 0;
    if (r->sr.on) {
        size_t sr_y1 = rows < 4 ? rows : 4;
        if (y0 < sr_y1 && y1 > 1)
            return 0;
    }
    return 1;
}

static int bar_row_changed(const tui_render *r, size_t y, int bar, const tui_scrollbar *g)
{
    if (bar != r->prev_bar)
        return 1;
    if (!bar)
        return 0;
    {
        int now_thumb = y >= g->thumb_top && y < g->thumb_top + g->thumb_height;
        int was_thumb = y >= r->prev_g.thumb_top && y < r->prev_g.thumb_top + r->prev_g.thumb_height;
        return now_thumb != was_thumb;
    }
}

static void scrollbar_cell(size_t y, const tui_scrollbar *g, char *cell, size_t cap)
{
    int thumb = y >= g->thumb_top && y < g->thumb_top + g->thumb_height;
    (void)snprintf(cell, cap, "%s%s\x1b[39m", tui_fg(thumb ? TUI_T_SCROLLBAR_THUMB : TUI_T_SCROLLBAR_TRACK),
                   thumb ? "\xe2\x94\x83" : "\xe2\x94\x82");
}

#define KITTY_RES_TAG "\x1b_Pimg:kres\x1b\\"

typedef struct {
    int kind;    /* TUI_IMG_NONE, TUI_IMG_KITTY, TUI_IMG_ITERM2 */
    int role;    /* 1 = graphics row, 2 = reservation row */
    int rows;    /* total rows in the image block */
    int cols;    /* image width in cells */
    unsigned id; /* Kitty image ID */
} row_img;

/* Row y of the viewport as it is to be shown; malloc'd. *ri receives image block
 * metadata when row y carries a live Kitty/iTerm2 image or Kitty reservation row. */
static char *viewport_row(tui_render *r, size_t y, size_t h, size_t rows, int bar, const tui_scrollbar *g,
                          int has_jump, size_t box_top, row_img *ri)
{
    size_t i = r->sc.top + y, c0, c1;
    const char *line = i < r->sc.content ? content_at(r, i) : "";
    tui_image_meta im;
    char fb_buf[224];
    char *s;
    memset(ri, 0, sizeof *ri);

    if (tui_image_line_meta(line, &im)) {
        if (image_block_visible(r, i, &im, h, rows, has_jump, box_top)) {
            if (im.role == 1) {
                ri->kind = im.kind;
                ri->role = 1;
                ri->rows = im.rows;
                ri->cols = im.cols;
                ri->id = im.id;
                return strdup(line);
            }
            if (im.kind == TUI_IMG_KITTY) {
                ri->kind = TUI_IMG_KITTY;
                ri->role = 2;
                ri->rows = im.rows;
                ri->cols = im.cols;
                return strdup(KITTY_RES_TAG);
            }
            line = ""; /* iTerm2 reservation row: blank cells, scrollbar still drawn if active */
        } else {
            size_t bstart = i >= (size_t)im.offset ? i - (size_t)im.offset : 0;
            int first_vis = (i == bstart) || (bstart < r->sc.top && y == 0);
            if (first_vis && im.fallback[0]) {
                size_t cols = content_cols(r);
                size_t fit = tui_fit(im.fallback, strlen(im.fallback), cols);
                (void)snprintf(fb_buf, sizeof fb_buf, "\x1b[2m%.*s\x1b[0m", (int)fit, im.fallback);
                line = fb_buf;
            } else {
                line = "";
            }
        }
    }

    if (has_jump && y + 1 == r->sc.height) {
        /* the jump button over the right end of the last row */
        size_t cols = content_cols(r), keep = cols > JUMP_W + 2 * JUMP_MARGIN ? cols - JUMP_W - 2 * JUMP_MARGIN : 0, fit, w;
        char buf[1024];
        fit = tui_fit(line, strlen(line), keep);
        w = tui_width(line, fit);
        if (keep && fit < 700)
            (void)snprintf(buf, sizeof buf, "%.*s\x1b[0m%*s" JUMP_STYLE JUMP_BUTTON "\x1b[0m%*s", (int)fit, line,
                           (int)(keep - w) + JUMP_MARGIN, "", JUMP_MARGIN, "");
        else
            (void)snprintf(buf, sizeof buf, "%s", "");
        s = strdup(buf);
    } else {
        char *m = match_line(r, line, i);
        const char *shown = m ? m : line;
        if (tui_selection_cols(&r->sel, i, tui_width(line, strlen(line)), &c0, &c1))
            s = tui_line_highlight(shown, c0, c1);
        else
            s = strdup(shown);
        free(m);
    }
    if (s && bar) {
        char cell[48], *b;
        scrollbar_cell(y, g, cell, sizeof cell);
        b = tui_line_bar(s, r->cols > 0 ? (size_t)r->cols : 1, cell);
        free(s);
        s = b;
    }
    return s;
}

/* ---- transcript search ------------------------------------------------------ */

static int moved(tui_render *r, int did);

/* A hash of the transcript, to tell when the matches are stale. */
static uint64_t content_sig(tui_render *r)
{
    uint64_t h = 1469598103934665603ULL;
    size_t n = r->view.n + r->body.n;
    for (size_t i = 0; i < n; i++) {
        for (const unsigned char *p = (const unsigned char *)content_at(r, i); *p; p++)
            h = (h ^ *p) * 1099511628211ULL;
        h = (h ^ '\n') * 1099511628211ULL;
    }
    return h;
}

/* Pi's refreshSearch: finds the matches again when the query or the text
 * changed, selects one as the mode says, and scrolls it into view. */
static void search_refresh(tui_render *r)
{
    long exact, base;
    int reveal, changed;
    uint64_t sig;
    if (!r->sr.on)
        return;
    if (!r->sr.q[strspn(r->sr.q, " \t\r\n")]) {
        tui_found_free(&r->sr.f);
        r->sr.valid = 0;
        r->sr.sel = -1;
        r->sr.has_key = 0;
        r->sr.mode = TUI_PICK_RETAIN;
        return;
    }
    reveal = r->sr.mode != TUI_PICK_RETAIN;
    sig = content_sig(r);
    changed = !r->sr.valid || sig != r->sr.sig;
    if (changed) {
        tui_found_free(&r->sr.f);
        if (tui_search_find(r->view.n + r->body.n, content_at, r, r->sr.q, &r->sr.f) != 0)
            return;
        r->sr.sig = sig;
        r->sr.valid = 1;
    } else if (!reveal) {
        return;
    }
    exact = changed ? (r->sr.has_key ? tui_found_by_key(&r->sr.f, r->sr.key) : -1) : r->sr.sel;
    base = exact >= 0 ? exact : r->sr.sel;
    r->sr.sel = tui_search_pick(&r->sr.f, r->sr.mode, base, r->sr.anchor);
    r->sr.has_key = r->sr.sel >= 0;
    if (r->sr.has_key)
        tui_hit_key(&r->sr.f, (size_t)r->sr.sel, r->sr.key);
    r->sr.mode = TUI_PICK_RETAIN;
    if (reveal && r->sr.sel >= 0 && r->sc.height > 0) {
        size_t before = r->sc.top;
        tui_scroll_to(&r->sc, tui_search_reveal(&r->sc, &r->sr.f, (size_t)r->sr.sel), 1);
        (void)moved(r, r->sc.top != before);
    }
}

void tui_render_search_keys(tui_render *r, const char *prev, const char *next)
{
    (void)snprintf(r->sr.prev, sizeof r->sr.prev, "%s", prev);
    (void)snprintf(r->sr.next, sizeof r->sr.next, "%s", next);
}

int tui_render_search_toggle(tui_render *r)
{
    if (!r->full)
        return 0;
    if (r->sr.on) {
        tui_render_search_close(r);
        return 1;
    }
    memset(&r->sr.f, 0, sizeof r->sr.f);
    r->sr.on = 1;
    r->sr.q[0] = '\0';
    r->sr.cur = 0;
    r->sr.valid = 0;
    r->sr.sel = -1;
    r->sr.has_key = 0;
    r->sr.anchor = r->sc.top;
    r->sr.mode = TUI_PICK_QUERY;
    r->sr.box_x = r->sr.box_w = r->sr.box_h = 0;
    memset(&r->sr.hits, 0, sizeof r->sr.hits);
    return 1;
}

void tui_render_search_close(tui_render *r)
{
    if (!r->sr.on)
        return;
    tui_found_free(&r->sr.f);
    r->sr.on = 0;
    r->sr.cur = 0;
    r->sr.valid = 0;
    r->sr.box_x = r->sr.box_w = r->sr.box_h = 0;
    memset(&r->sr.hits, 0, sizeof r->sr.hits);
    r->repaint = 1;
}

int tui_render_search_active(const tui_render *r)
{
    return r->sr.on;
}

const char *tui_render_search_query(const tui_render *r)
{
    return r->sr.q;
}

size_t tui_render_search_cursor(const tui_render *r)
{
    return r->sr.cur;
}

void tui_render_search_set(tui_render *r, const char *query)
{
    if (!r->sr.on)
        return;
    if (strcmp(query, r->sr.q) == 0) {
        r->sr.cur = strlen(r->sr.q);
        return;
    }
    r->sr.anchor = r->sr.valid && r->sr.sel >= 0 ? r->sr.f.segs[r->sr.f.hits[r->sr.sel].first].row : r->sc.top;
    (void)snprintf(r->sr.q, sizeof r->sr.q, "%s", query);
    r->sr.cur = strlen(r->sr.q);
    r->sr.mode = TUI_PICK_QUERY;
    r->sr.valid = 0;
    r->sr.sel = -1;
}

int tui_render_search_key(tui_render *r, const tui_key *k)
{
    char next[sizeof r->sr.q];
    size_t cur;
    if (!r->sr.on || !k)
        return 0;
    (void)snprintf(next, sizeof next, "%s", r->sr.q);
    cur = r->sr.cur;
    if (!tui_search_edit(next, sizeof next, &cur, k))
        return 0;
    if (strcmp(next, r->sr.q) != 0)
        tui_render_search_set(r, next);
    r->sr.cur = cur;
    return 1;
}

int tui_render_search_hit(const tui_render *r, int x, int y)
{
    size_t sx, sy;
    if (!r->full || !r->sr.on || r->sr.box_w == 0 || r->sr.box_h == 0 || x < 0 || y < 0)
        return 0;
    sx = (size_t)x;
    sy = (size_t)y;
    if (sy < 1 || sy >= 1 + r->sr.box_h || sx < r->sr.box_x || sx >= r->sr.box_x + r->sr.box_w)
        return 0;
    if (sy == 3) {
        size_t col = sx - r->sr.box_x;
        if (r->sr.hits.prev_x1 > r->sr.hits.prev_x0 && col >= r->sr.hits.prev_x0 && col < r->sr.hits.prev_x1)
            return -1;
        if (r->sr.hits.next_x1 > r->sr.hits.next_x0 && col >= r->sr.hits.next_x0 && col < r->sr.hits.next_x1)
            return 1;
    }
    return 2;
}

void tui_render_search_step(tui_render *r, int dir)
{
    if (r->sr.on && r->sr.q[0])
        r->sr.mode = dir < 0 ? TUI_PICK_PREV : TUI_PICK_NEXT;
}

size_t tui_render_search_hits(const tui_render *r, long *index)
{
    if (index)
        *index = r->sr.sel;
    return r->sr.valid ? r->sr.f.nhits : 0;
}

/* Pi's overlay: top-right, 40% of the width but at least 32, one cell in
 * from the edge. Draws the box over rows 1..3 of next. */
static void search_overlay(tui_render *r, char **next, size_t rows)
{
    size_t cols = r->cols > 0 ? (size_t)r->cols : 1, avail = cols > 2 ? cols - 2 : 1, w = cols * 4 / 10, box_x;
    tui_lines box = {NULL, 0, 0};
    tui_search_hit_cols hits = {0, 0, 0, 0};
    if (w < 32)
        w = 32;
    if (w > avail)
        w = avail;
    box_x = 1 + avail - w;
    r->sr.box_x = box_x;
    r->sr.box_w = w;
    r->sr.box_h = 0;
    r->sr.hits = hits;
    if (tui_search_box(r->sr.q, r->sr.cur, r->sr.sel, r->sr.valid ? r->sr.f.nhits : 0, r->sr.prev, r->sr.next, w, &box,
                       &hits) == 0) {
        size_t drawn = 0;
        for (size_t k = 0; k < box.n && 1 + k < rows; k++) {
            char *line = tui_line_splice(next[1 + k], box_x, w, box.lines[k]);
            if (line) {
                free(next[1 + k]);
                next[1 + k] = line;
            }
            drawn++;
        }
        r->sr.box_h = drawn;
        if (drawn >= 3)
            r->sr.hits = hits;
    }
    tui_lines_clear(&box);
}

/* The box (tui_render_box) centred over the H viewport rows of next: where its first row and column are. */
static void box_place(const tui_render *r, size_t h, size_t *top, size_t *left)
{
    size_t cols = r->cols > 0 ? (size_t)r->cols : 1;
    *top = r->box.n < h ? (h - r->box.n) / 2 : 0;
    *left = r->box_w < cols ? (cols - r->box_w) / 2 : 0;
}

static void box_overlay(tui_render *r, char **next, size_t h)
{
    size_t top, left;
    box_place(r, h, &top, &left);
    for (size_t k = 0; k < r->box.n && top + k < h; k++) {
        char *line = tui_line_splice(next[top + k], left, r->box_w, r->box.lines[k]);
        if (line) {
            free(next[top + k]);
            next[top + k] = line;
        }
    }
}

int tui_render_box(tui_render *r, const char *const *lines, size_t n, size_t width, int crow, int ccol)
{
    tui_lines_clear(&r->box);
    r->box_w = width;
    r->box_crow = crow;
    r->box_ccol = ccol;
    for (size_t i = 0; i < n; i++)
        if (tui_lines_add(&r->box, lines[i], strlen(lines[i])) != 0)
            return -1;
    return 0;
}

int tui_render_hit(const tui_render *r, int x, int y, int *line, int *col)
{
    size_t top, left, skip;
    *line = *col = -1;
    if (!r->full || x < 0 || y < 0)
        return TUI_HIT_VIEW;
    (void)dock_rows(r, &skip);
    if ((size_t)y >= r->vh) {
        *line = (int)(skip + (size_t)y - r->vh);
        *col = x;
        return TUI_HIT_DOCK;
    }
    box_place(r, r->vh, &top, &left);
    if (r->box.n && (size_t)y >= top && (size_t)y < top + r->box.n && (size_t)x >= left && (size_t)x < left + r->box_w) {
        *line = (int)((size_t)y - top);
        *col = (int)((size_t)x - left);
        return TUI_HIT_BOX;
    }
    return TUI_HIT_VIEW;
}

/* Draws the frame: each row that changed, at its place. */
static int paint(tui_render *r)
{
    size_t rows = r->rows > 0 ? (size_t)r->rows : 1, skip, nd, h;
    size_t box_top = 0, box_left = 0;
    char **next;
    row_img *rimg;
    int *row_changed;
    unsigned char *cur_iterm2, *iterm2_dirty;
    tui_scrollbar g = {0, 0};
    int bar, has_jump, frame_has_kitty = 0, clear_kitty = 0;
    if (sync_view(r) != 0)
        return -1;
    nd = dock_rows(r, &skip);
    h = rows - nd;
    tui_scroll_layout(&r->sc, r->view.n + r->body.n, h);
    r->vh = h;
    search_refresh(r);
    bar = bar_visible(r) && tui_scrollbar_geometry(&r->sc, &g);
    has_jump = !r->sc.follow && r->sc.top < tui_scroll_max(&r->sc) && h > 0;
    if (r->box.n)
        box_place(r, h, &box_top, &box_left);
    next = calloc(rows, sizeof *next);
    rimg = calloc(rows, sizeof *rimg);
    row_changed = calloc(rows, sizeof *row_changed);
    cur_iterm2 = calloc(rows, sizeof *cur_iterm2);
    iterm2_dirty = calloc(rows, sizeof *iterm2_dirty);
    if (!next || !rimg || !row_changed || !cur_iterm2 || !iterm2_dirty) {
        free(next);
        free(rimg);
        free(row_changed);
        free(cur_iterm2);
        free(iterm2_dirty);
        return -1;
    }
    for (size_t y = 0; y < rows; y++) {
        next[y] = y < h ? viewport_row(r, y, h, rows, bar, &g, has_jump, box_top, &rimg[y])
                        : strdup(r->dock.lines[skip + y - h]);
        if (!next[y]) {
            for (size_t j = 0; j < y; j++)
                free(next[j]);
            free(next);
            free(rimg);
            free(row_changed);
            free(cur_iterm2);
            free(iterm2_dirty);
            return -1;
        }
        if (rimg[y].kind == TUI_IMG_KITTY && rimg[y].role == 1) {
            frame_has_kitty = 1;
        } else if (rimg[y].kind == TUI_IMG_ITERM2 && rimg[y].role == 1) {
            size_t span = rimg[y].rows > 0 ? (size_t)rimg[y].rows : 1;
            size_t y0 = y + 1 >= span ? y + 1 - span : 0;
            int dirty = r->repaint || r->nscreen != rows || strcmp(r->screen[y], next[y]) != 0 ||
                        bar_row_changed(r, y, bar, &g);
            for (size_t k = y0; k <= y; k++) {
                cur_iterm2[k] = 1;
                if (dirty)
                    iterm2_dirty[k] = 1;
            }
        }
    }
    if (r->sr.on)
        search_overlay(r, next, rows);
    if (r->box.n)
        box_overlay(r, next, h);

    if (r->kitty_on_screen) {
        if (r->repaint || r->nscreen != rows || r->sc.top != r->prev_top) {
            clear_kitty = 1;
        } else {
            for (size_t y = 0; y < rows; y++) {
                if (strcmp(r->screen[y], next[y]) != 0 &&
                    ((rimg[y].kind == TUI_IMG_KITTY && rimg[y].role == 1) ||
                     strstr(r->screen[y], "\x1b_G") != NULL)) {
                    clear_kitty = 1;
                    break;
                }
            }
        }
    }

    out_str(r, SYNC_ON);
    out_str(r, CURSOR_HIDE);
    if (r->repaint || r->nscreen != rows)
        kitty_sent_clear(r);
    if (clear_kitty)
        out_str(r, tui_image_kitty_delete_placements());
    if (r->repaint || r->nscreen != rows)
        out_str(r, "\x1b[2J");
    for (size_t y = 0; y < rows; y++) {
        size_t e = y; /* the last row of a run that wraps (TUI_ROW_WRAPS): written as one line, autowrap on */
        int changed = r->repaint || r->nscreen != rows;
        char pos[32];
        if (rimg[y].kind == TUI_IMG_KITTY) {
            int content_changed = changed || strcmp(r->screen[y], next[y]) != 0;
            int bar_changed = bar_row_changed(r, y, bar, &g);
            if (!content_changed && r->prev_iterm2 && y < r->nscreen && r->prev_iterm2[y])
                content_changed = 1;
            if (content_changed || clear_kitty) {
                row_changed[y] = 1;
                (void)snprintf(pos, sizeof pos, "\x1b[%zu;1H", y + 1);
                out_str(r, pos);
                out_str(r, ROW_END ROW_CLEAR);
                if (bar && r->cols > 0) {
                    char cell[48];
                    scrollbar_cell(y, &g, cell, sizeof cell);
                    (void)snprintf(pos, sizeof pos, "\x1b[%zu;%dH", y + 1, r->cols);
                    out_str(r, pos);
                    out_str(r, cell);
                    out_str(r, ROW_END);
                }
            } else if (bar_changed && r->cols > 0) {
                /* Scrollbar sits at column r->cols (strictly right of the image when r->cols > 2):
                 * update just that cell so the Kitty placement is neither cleared nor re-sent. */
                if (r->cols <= 2)
                    row_changed[y] = 1;
                (void)snprintf(pos, sizeof pos, "\x1b[%zu;%dH", y + 1, r->cols);
                out_str(r, pos);
                if (bar) {
                    char cell[48];
                    scrollbar_cell(y, &g, cell, sizeof cell);
                    out_str(r, cell);
                } else {
                    out_str(r, ROW_END " ");
                }
                out_str(r, ROW_END);
            }
            continue;
        }
        if (rimg[y].kind == TUI_IMG_ITERM2 && rimg[y].role == 1) {
            size_t span = rimg[y].rows > 0 ? (size_t)rimg[y].rows : 1;
            size_t y0 = y + 1 >= span ? y + 1 - span : 0;
            if (!changed)
                changed = strcmp(r->screen[y], next[y]) != 0 || bar_row_changed(r, y, bar, &g);
            if (!changed && r->prev_iterm2 && y < r->nscreen && !r->prev_iterm2[y])
                changed = 1;
            for (size_t k = y0; !changed && k < y; k++) {
                if (row_changed[k])
                    changed = 1;
            }
            row_changed[y] = changed;
            if (changed) {
                (void)snprintf(pos, sizeof pos, "\x1b[%zu;1H", y + 1);
                out_str(r, pos);
                out_str(r, ROW_END ROW_CLEAR);
                if (bar && r->cols > 0) {
                    char cell[48];
                    scrollbar_cell(y, &g, cell, sizeof cell);
                    (void)snprintf(pos, sizeof pos, "\x1b[%zu;%dH", y + 1, r->cols);
                    out_str(r, pos);
                    out_str(r, cell);
                    out_str(r, ROW_END);
                    (void)snprintf(pos, sizeof pos, "\x1b[%zu;1H", y + 1);
                    out_str(r, pos);
                }
                out_str(r, next[y]);
                out_str(r, ROW_END);
            }
            continue;
        }
        while (e + 1 < rows && row_wraps(next[e]) && rimg[e + 1].kind == TUI_IMG_NONE)
            e++;
        for (size_t k = y; !changed && k <= e; k++) {
            changed = strcmp(r->screen[k], next[k]) != 0;
            if (!changed && r->prev_iterm2 && k < r->nscreen && r->prev_iterm2[k] &&
                (!cur_iterm2[k] || iterm2_dirty[k]))
                changed = 1;
        }
        if (!changed) {
            y = e;
            continue;
        }
        for (size_t k = y; k <= e; k++)
            row_changed[k] = 1;
        (void)snprintf(pos, sizeof pos, "\x1b[%zu;1H", y + 1);
        out_str(r, pos);
        if (e > y)
            out_str(r, "\x1b[?7h");
        for (size_t k = y; k <= e; k++)
            out_str(r, next[k]); /* the rows before e fill the width: nothing of them is left to clear */
        out_str(r, ROW_END);
        if (e > y)
            out_str(r, "\x1b[?7l");
        if (tui_width(next[e], strlen(next[e])) < (r->cols > 0 ? (size_t)r->cols : 1))
            out_str(r, ROW_CLEAR);
        y = e;
    }
    if (frame_has_kitty) {
        for (size_t y = 0; y < h; y++) {
            if (rimg[y].kind == TUI_IMG_KITTY && rimg[y].role == 1) {
                int redraw = row_changed[y] || clear_kitty;
                size_t span = rimg[y].rows > 0 ? (size_t)rimg[y].rows : 1;
                size_t end = y + span < h ? y + span : h;
                for (size_t k = y + 1; !redraw && k < end; k++) {
                    if (row_changed[k])
                        redraw = 1;
                }
                if (redraw) {
                    char pos[32];
                    (void)snprintf(pos, sizeof pos, "\x1b[%zu;1H", y + 1);
                    out_str(r, pos);
                    if (rimg[y].id > 0 && kitty_sent_has(r, rimg[y].id)) {
                        char place[96];
                        if (tui_image_kitty_place(rimg[y].id, rimg[y].cols, rimg[y].rows, place, sizeof place) > 0)
                            out_str(r, place);
                        else
                            out_str(r, next[y]);
                    } else {
                        out_str(r, next[y]);
                        kitty_sent_add(r, rimg[y].id);
                    }
                    out_str(r, ROW_END);
                }
            }
        }
    }
    free(rimg);
    free(row_changed);
    free(iterm2_dirty);
    free_screen(r);
    r->screen = next;
    r->prev_iterm2 = cur_iterm2;
    r->nscreen = rows;
    r->repaint = 0;
    r->kitty_on_screen = frame_has_kitty;
    r->prev_top = r->sc.top;
    r->prev_bar = bar;
    r->prev_g = g;
    if (r->box.n) { /* the box has the cursor, or nobody does */
        size_t top, left;
        box_place(r, h, &top, &left);
        if (r->box_crow >= 0 && top + (size_t)r->box_crow < h) {
            char pos[48];
            (void)snprintf(pos, sizeof pos, "\x1b[%zu;%zuH", top + (size_t)r->box_crow + 1, left + (size_t)r->box_ccol + 1);
            out_str(r, pos);
            out_str(r, CURSOR_SHOW);
        }
    } else if (!r->sr.on && r->dcrow >= 0 && (size_t)r->dcrow >= skip && (size_t)r->dcrow - skip < nd) {
        char pos[48];
        (void)snprintf(pos, sizeof pos, "\x1b[%zu;%dH", h + (size_t)r->dcrow - skip + 1, r->dccol + 1);
        out_str(r, pos);
        out_str(r, CURSOR_SHOW);
    }
    out_str(r, SYNC_OFF);
    return out_flush(r);
}

static int set_lines(tui_lines *l, const char *const *lines, size_t n, size_t cols)
{
    tui_lines_clear(l);
    for (size_t i = 0; i < n; i++) {
        int rc = cols ? tui_line_layout(lines[i], cols, l) : tui_lines_add(l, lines[i], strlen(lines[i]));
        if (rc != 0)
            return -1;
    }
    return 0;
}

int tui_render_draw_split(tui_render *r, const char *const *lines, size_t n, size_t split, int crow, int ccol, int rows)
{
    if (!r->full)
        return tui_render_draw(r, lines, n, crow, ccol, rows);
    if (split > n)
        split = n;
    r->rows = rows;
    if (set_lines(&r->body, lines, split, content_cols(r)) != 0 || set_lines(&r->dock, lines + split, n - split, 0) != 0)
        return -1;
    r->dcrow = crow >= 0 && (size_t)crow >= split ? crow - (int)split : -1;
    r->dccol = ccol;
    return paint(r);
}

/* Writes lines to the normal screen, each on its own row, then a new line. */
static void print_lines(tui_render *r, const tui_lines *l)
{
    for (size_t i = 0; i < l->n; i++) {
        out_str(r, "\r\x1b[2K");
        out_str(r, l->lines[i]);
        out_str(r, "\x1b[0m\r\n");
    }
}

/* Leaves the alternate screen; print: the transcript follows on the normal
 * screen (and the dock, with_dock). */
static int leave(tui_render *r, int print, int with_dock)
{
    if (r->kitty_ever) {
        out_str(r, tui_image_kitty_delete_all());
        (void)out_flush(r);
        r->kitty_on_screen = 0;
    }
    kitty_sent_clear(r);
    tui_term_alt(r->fd, 0);
    r->full = 0;
    tui_render_search_close(r);
    free_screen(r);
    if (print) {
        (void)sync_view(r);
        out_str(r, SYNC_ON);
        print_lines(r, &r->view);
        print_lines(r, &r->body);
        if (with_dock)
            print_lines(r, &r->dock);
        out_str(r, CURSOR_SHOW SYNC_OFF);
    }
    tui_lines_clear(&r->body);
    free_prev(r);
    r->at_row = 0;
    r->crow = -1;
    return out_flush(r);
}

static void enter(tui_render *r)
{
    tui_term_alt(r->fd, 1);
    r->full = 1;
    r->repaint = 1;
    kitty_sent_clear(r);
    free_screen(r);
}

int tui_render_fullscreen(tui_render *r, int on, int cols, int rows)
{
    tui_render_size(r, cols, rows);
    if (on && !r->full) {
        if (r->nprev > 0 && tui_render_finish(r) != 0)
            return -1;
        if (r->kitty_ever) {
            out_str(r, tui_image_kitty_delete_all());
            (void)out_flush(r);
            r->kitty_on_screen = 0;
        }
        tui_scroll_init(&r->sc);
        r->sel.on = 0;
        enter(r);
        return 0;
    }
    if (!on && r->full)
        return leave(r, 1, 0);
    return 0;
}

int tui_render_is_fullscreen(const tui_render *r)
{
    return r->full;
}

void tui_render_size(tui_render *r, int cols, int rows)
{
    if (cols != r->cols)
        r->repaint = 1;
    r->cols = cols;
    r->rows = rows;
}

void tui_render_options(tui_render *r, int bar, int exit_transcript)
{
    if (bar != r->bar)
        r->repaint = 1;
    r->bar = bar;
    r->exit_transcript = exit_transcript;
}

void tui_render_hide_links(tui_render *r, int hide)
{
    r->hide_links = hide;
}

/* After the view moved: the auto scrollbar shows for a while. */
static int moved(tui_render *r, int did)
{
    if (did)
        r->bar_until = clock_ms() + BAR_SHOW_MS;
    return did;
}

int tui_render_scroll(tui_render *r, long lines)
{
    return r->full && lines ? moved(r, tui_scroll_by(&r->sc, lines)) : 0;
}

int tui_render_page(tui_render *r, int dir)
{
    return r->full ? tui_render_scroll(r, tui_scroll_page(&r->sc, dir)) : 0;
}

int tui_render_edge(tui_render *r, int end)
{
    size_t top = r->sc.top;
    int follow = r->sc.follow;
    if (!r->full)
        return 0;
    if (end)
        tui_scroll_end(&r->sc);
    else
        tui_scroll_start(&r->sc);
    return moved(r, r->sc.top != top || r->sc.follow != follow);
}

int tui_render_scrolled(const tui_render *r)
{
    return r->full && !r->sc.follow && r->sc.top < tui_scroll_max(&r->sc);
}

int tui_render_jump_hit(const tui_render *r, int x, int y)
{
    size_t cols = content_cols(r);
    return tui_render_scrolled(r) && y >= 0 && (size_t)y + 1 == r->sc.height && x >= 0 && cols > JUMP_W + 2 * JUMP_MARGIN &&
           (size_t)x + JUMP_W + 2 * JUMP_MARGIN >= cols && (size_t)x < cols;
}

int tui_render_mouse(tui_render *r, int what, int x, int y)
{
    size_t row = y > 0 ? (size_t)y : 0, col = x > 0 ? (size_t)x : 0;
    tui_point p, a, b;
    if (!r->full)
        return 0;
    if (what == TUI_MOUSE_PRESS) {
        r->selecting = row < r->vh;
        r->sel.on = r->selecting;
        r->sel.anchor = r->sel.focus = (tui_point){r->sc.top + row, col};
        return 0;
    }
    if (!r->selecting)
        return 0;
    if (r->vh > 0 && row >= r->vh)
        row = r->vh - 1;
    p = (tui_point){r->sc.top + row, col};
    r->sel.focus = p;
    if (what != TUI_MOUSE_RELEASE)
        return 0;
    r->selecting = 0;
    if (!tui_selection_bounds(&r->sel, &a, &b)) {
        r->sel.on = 0;
        return 0;
    }
    return 1;
}

char *tui_render_link_at(tui_render *r, int x, int y)
{
    size_t row = y > 0 ? (size_t)y : 0, i;
    if (!r->full || row >= r->vh)
        return NULL;
    if (!r->sc.follow && r->sc.top < tui_scroll_max(&r->sc) && row + 1 == r->sc.height)
        return NULL; /* the jump-to-latest label */
    i = r->sc.top + row;
    return i < r->sc.content ? tui_line_link_at(content_at(r, i), x > 0 ? (size_t)x : 0) : NULL;
}

char *tui_render_selection(tui_render *r)
{
    return r->sel.on ? tui_selection_text(&r->sel, content_at, r) : NULL;
}

long tui_render_wake(const tui_render *r)
{
    long left;
    if (!r->full || r->bar != TUI_BAR_AUTO || r->bar_until == 0)
        return -1;
    left = r->bar_until - clock_ms();
    return left >= 0 ? left + 1 : -1;
}

int tui_render_pause(tui_render *r)
{
    if (!r->full)
        return tui_render_finish(r);
    if (r->kitty_ever) {
        out_str(r, tui_image_kitty_delete_all());
        (void)out_flush(r);
        r->kitty_on_screen = 0;
    }
    kitty_sent_clear(r);
    tui_term_alt(r->fd, 0);
    free_screen(r);
    return 0;
}

int tui_render_resume(tui_render *r)
{
    if (r->full) {
        enter(r);
        return 0;
    }
    free_prev(r);
    r->at_row = 0;
    r->crow = -1;
    r->invalid = 0;
    return 0;
}
