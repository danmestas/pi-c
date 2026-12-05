/* Terminal image previews (image.c): Kitty graphics and iTerm2 OSC 1337
 * protocol detection, cell pixel sizing, aspect-preserving layout, PNG
 * transcoding with bounded LRU cache, and fallback text placeholders. */
#ifndef PIC_TUI_IMAGE_H
#define PIC_TUI_IMAGE_H

#include <stddef.h>

#include "width.h"

enum {
    TUI_IMG_NONE = 0,
    TUI_IMG_KITTY = 1,
    TUI_IMG_ITERM2 = 2,
};

/* Detects terminal image graphics support from environment variables.
 * PI_IMAGE_PROTOCOL ("kitty", "iterm2", "none", "0") wins over auto-detection.
 * Multiplexers (tmux, screen) return TUI_IMG_NONE unless overridden. */
int tui_image_detect(void);

/* Queries single-cell pixel size on fd via TIOCGWINSZ, clamped to 4..64 x 8..128.
 * Falls back to 9x18 when unavailable. */
void tui_image_cell_px(int fd, int *cw, int *ch);

/* Computes cell columns and rows (both >= 1) preserving aspect ratio for an image
 * of w x h pixels inside max_cols x max_rows cells of cw x ch pixels, without
 * upscaling past native pixels. optimize_aspect chooses the cell count with lower
 * aspect distortion (used for Kitty). */
void tui_image_fit_cells(long w, long h, int cw, int ch, int max_cols, int max_rows, int optimize_aspect,
                         int *out_cols, int *out_rows);

/* Allocates the next unique positive Kitty graphics image ID. */
unsigned tui_image_next_id(void);

/* Encodes PNG bytes as a 4096-byte chunked Kitty graphics APC sequence
 * (a=T,f=100,q=2,C=1). Caller frees the returned NUL-terminated string. */
char *tui_image_encode_kitty(const unsigned char *png, size_t png_len, int cols, int rows, unsigned image_id);

/* Encodes raw image bytes as an iTerm2 OSC 1337 inline image sequence, prefixed
 * with CSI (rows-1) A when rows > 1. Caller frees the returned string. */
char *tui_image_encode_iterm2(const unsigned char *raw, size_t raw_len, int cols, int rows, const char *filename);

/* Kitty graphics delete sequences: all images+data (d=A) and placements only (d=a). */
const char *tui_image_kitty_delete_all(void);
const char *tui_image_kitty_delete_placements(void);

/* Formats a Kitty graphics placement sequence (a=p,q=2,C=1,...,i=ID,p=1) for an
 * image already transmitted in the current screen session. Returns bytes written
 * excluding the NUL terminator, or 0 on invalid arguments / insufficient cap. */
size_t tui_image_kitty_place(unsigned image_id, int cols, int rows, char *out, size_t cap);

/* Formats a muted fallback placeholder, e.g. "[Image: image/png 1200x800 (42 KB)]".
 * Returns bytes written excluding the NUL terminator. */
size_t tui_image_fallback(const char *mime, long w, long h, size_t bytes, const char *filename, char *out, size_t cap);

/* Renders an image into out as terminal graphics lines (with reservation rows and
 * internal metadata markers for fullscreen clipping) or a single muted fallback
 * line when show_images == 0, protocol == TUI_IMG_NONE, input is invalid, or
 * transcoding fails. max_rows > 0 caps height for short viewports (<= 0 uses
 * the default cap of 12). Returns 0 on success, -1 on OOM. */
int tui_image_render(const unsigned char *data, size_t len, const char *mime, const char *filename, int term_cols,
                     int max_rows, int cell_w, int cell_h, int protocol, int show_images, tui_lines *out);

/* Frees all entries in the internal Kitty PNG transcode LRU cache. */
void tui_image_cache_clear(void);

/* ---- line inspection helpers (width.c, viewport.c, render.c) ---- */

/* 1 when line contains a Kitty APC (\x1b_G) or iTerm2 OSC 1337 (\x1b]1337;File=) sequence. */
int tui_image_is_line(const char *line);

/* Metadata describing a line belonging to an image block. */
typedef struct {
    int kind;           /* TUI_IMG_NONE, TUI_IMG_KITTY, TUI_IMG_ITERM2 */
    int role;           /* 0 = ordinary line, 1 = graphics row, 2 = reservation row */
    int rows;           /* total rows in the image block (>= 1) */
    int offset;         /* 0-based index of this row within the block (0..rows-1) */
    int cols;           /* image width in cells (0 when unknown) */
    unsigned id;        /* Kitty graphics image ID (0 when unknown/non-Kitty) */
    char fallback[160]; /* clean fallback text when clipped or obscured */
} tui_image_meta;

/* Extracts image block metadata from line (internal marker or raw Kitty/iTerm2
 * sequence). Returns 1 if line is part of an image block, 0 otherwise. */
int tui_image_line_meta(const char *line, tui_image_meta *meta);

#endif
