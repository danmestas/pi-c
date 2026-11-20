/* Syntax highlighting for fenced code blocks (highlight.c).
 * Pure function: no I/O, no globals. Small hand-written lexers, linear time,
 * safe on arbitrary bytes. Token classes and default colours follow Pi's
 * syntax theme tokens (syntaxComment, syntaxKeyword, syntaxFunction,
 * syntaxVariable, syntaxString, syntaxNumber, syntaxType, syntaxOperator,
 * syntaxPunctuation) plus diff add/del/meta. */
#ifndef PIC_TUI_HIGHLIGHT_H
#define PIC_TUI_HIGHLIGHT_H

#include <stddef.h>

typedef enum {
    TUI_HL_COMMENT,
    TUI_HL_KEYWORD,
    TUI_HL_FUNCTION,
    TUI_HL_VARIABLE,
    TUI_HL_STRING,
    TUI_HL_NUMBER,
    TUI_HL_TYPE,
    TUI_HL_OPERATOR,
    TUI_HL_PUNCT,
    TUI_HL_ADD,
    TUI_HL_DEL,
    TUI_HL_META,
    TUI_HL_N
} tui_hl_class;

/* One SGR opening sequence per class (e.g. "\x1b[38;2;138;149;224m"), or
 * NULL to leave that class unstyled. Strings must outlive the call. */
typedef struct {
    const char *sgr[TUI_HL_N];
} tui_hl_theme;

extern const tui_hl_theme tui_hl_theme_dark;  /* Pi's dark theme colours */
extern const tui_hl_theme tui_hl_theme_light; /* Pi's light theme colours */

/* Whether lang (a fence info string) names a language tui_highlight lexes
 * specifically; 0 for NULL, empty or unknown. */
int tui_highlight_known(const char *lang);

/* Highlights code[0..len) as language lang (a fence info string such as
 * "c", "ts" or "python title=x"; NULL or unknown uses a generic lexer for
 * strings, numbers and comments). On success *out is a malloc'd NUL-terminated
 * string the caller frees, and *out_len its length. Supported: c, c++, shell,
 * python, js/ts, json, go, rust, diff, markdown, yaml, sql.
 *
 * Every styled span is "SGR text ESC[0m" and never crosses a '\n', so each
 * output line is self-contained and wraps cleanly with tui_wrap. ESC bytes in
 * the input are dropped. A NULL theme yields the text unstyled. Returns 0, or
 * -1 on out of memory. */
int tui_highlight(const char *lang, const char *code, size_t len, const tui_hl_theme *theme,
                  char **out, size_t *out_len);

#endif
