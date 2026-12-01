/* Inputs that are files by nature (input.c): AGENTS.md and the other
 * instruction files, models.json, the certificate bundle, and the prompt templates (prompts.c, which
 * lists their directories through pic_platform's input_list). They are read through this one function so a build
 * without a filesystem can supply them another way. */
#ifndef PIC_INPUT_H
#define PIC_INPUT_H

#include <stddef.h>

enum {
    /* Refuse a file not owned by the user or root, or writable by others,
     * or in such a directory (errno EPERM): for the certificate bundle. */
    PIC_INPUT_TRUSTED = 1,
    /* Over max: return the first max bytes and set *truncated, instead of
     * failing with EFBIG. */
    PIC_INPUT_TRUNCATE = 2,
};

/* The whole regular file at PATH (malloc'd, NUL-terminated, *len bytes), or
 * NULL with errno: ENOENT when it is missing (or not a regular file), EFBIG
 * when over MAX, EPERM when PIC_INPUT_TRUSTED refuses it. */
char *pic_input_read(const char *path, size_t max, int flags, size_t *len, int *truncated);

/* One UTF-8 step at S[0..N) (N > 0): returns the bytes consumed (1..4) and
 * sets *valid to 1 for a well-formed non-NUL UTF-8 sequence or 0 for a
 * maximal ill-formed subpart (WHATWG/Unicode substitution rule, rejecting raw
 * NUL, overlong encodings, UTF-16 surrogates U+D800..U+DFFF and > U+10FFFF). */
size_t pic_utf8_step(const char *s, size_t n, int *valid);

/* 1 when all N bytes of S are well-formed non-NUL UTF-8, 0 otherwise. */
int pic_utf8_valid(const char *s, size_t n);

/* Largest length <= N that does not split a valid multi-byte UTF-8 sequence
 * at the end of S[0..N). */
size_t pic_utf8_clip(const char *s, size_t n);

/* S[0..N) as valid NUL-terminated UTF-8 (malloc'd, *out_len set when non-NULL),
 * replacing every maximal ill-formed subpart and raw NUL with U+FFFD. NULL on
 * out of memory. */
char *pic_utf8_sanitize(const char *s, size_t n, size_t *out_len);

#endif
