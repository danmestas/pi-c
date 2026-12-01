/* Prompt templates (see prompts.h), matching Pi's prompt-templates.ts. */
#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "input.h"
#include "platform.h"
#include "prompts.h"

#define TEMPLATE_MAX (256u * 1024u)

/* ---- a growing string ---------------------------------------------------- */

void pic_sb_add(pic_sbuf *b, const char *s, size_t n) {
    if (b->oom) {
        return;
    }
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 64;
        char *grown;
        while (cap < b->len + n + 1) {
            cap *= 2;
        }
        if (!(grown = realloc(b->buf, cap))) {
            b->oom = 1;
            return;
        }
        b->buf = grown;
        b->cap = cap;
    }
    if (n) {
        memcpy(b->buf + b->len, s, n);
    }
    b->len += n;
    b->buf[b->len] = '\0';
}

/* The text so far (malloc'd, "" when nothing was added), or NULL when out of memory. */
char *pic_sb_take(pic_sbuf *b) {
    if (b->oom) {
        free(b->buf);
        return NULL;
    }
    if (!b->buf) {
        pic_sb_add(b, "", 0);
        if (b->oom) {
            return NULL;
        }
    }
    return b->buf;
}

static int is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; }

/* ---- arguments ----------------------------------------------------------- */

void pic_prompt_args_free(char **args, size_t n) {
    for (size_t i = 0; i < n; i++) {
        free(args[i]);
    }
    free(args);
}

static int args_push(char ***v, size_t *n, size_t *cap, pic_sbuf *cur) {
    char *s = pic_sb_take(cur);
    if (!s) {
        return -1;
    }
    if (*n == *cap) {
        char **grown = realloc(*v, (*cap ? *cap * 2 : 8) * sizeof **v);
        if (!grown) {
            free(s);
            return -1;
        }
        *v = grown;
        *cap = *cap ? *cap * 2 : 8;
    }
    (*v)[(*n)++] = s;
    memset(cur, 0, sizeof *cur);
    return 0;
}

char **pic_prompt_args(const char *s, size_t *n) {
    char **v = NULL;
    size_t cap = 0, len = strlen(s), quote_start = 0;
    pic_sbuf cur = {0};
    int has_token = 0;
    char in_quote = 0;
    *n = 0;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (in_quote) {
            if (c == '\\' && s[i + 1] == in_quote) {
                pic_sb_add(&cur, &in_quote, 1);
                i++;
            } else if (c == in_quote) {
                in_quote = 0;
            } else {
                pic_sb_add(&cur, &c, 1);
            }
        } else if ((c == '"' || c == '\'') && !has_token) {
            in_quote = c;
            quote_start = i;
            has_token = 1;
        } else if (is_space(c)) {
            if (has_token) {
                if (args_push(&v, n, &cap, &cur) != 0) {
                    goto oom;
                }
                has_token = 0;
            }
        } else {
            pic_sb_add(&cur, &c, 1);
            has_token = 1;
        }
        if (in_quote && i == len - 1) { /* unclosed: the quote is text, the rest parses normally */
            in_quote = 0;
            cur.len = 0;
            pic_sb_add(&cur, &s[quote_start], 1);
            i = quote_start;
        }
    }
    if (has_token && args_push(&v, n, &cap, &cur) != 0) {
        goto oom;
    }
    if (!v && !(v = malloc(sizeof *v))) {
        return NULL;
    }
    free(cur.buf);
    return v;
oom:
    pic_prompt_args_free(v, *n);
    free(cur.buf);
    *n = 0;
    return NULL;
}

/* ---- substitution -------------------------------------------------------- */

/* The decimal number at s (saturating), and its length in digits. */
static size_t digits(const char *s, size_t *value) {
    size_t n = 0, v = 0;
    while (isdigit((unsigned char)s[n])) {
        v = v > (SIZE_MAX - 9) / 10 ? SIZE_MAX / 10 - 1 : v * 10 + (size_t)(s[n] - '0');
        n++;
    }
    *value = v;
    return n;
}

/* COUNT arguments from index FROM (FROM < n), space separated, as many as there are. */
static void add_args(pic_sbuf *out, char *const *args, size_t n, size_t from, size_t count) {
    for (size_t i = from; i < n && i - from < count; i++) {
        if (i > from) {
            pic_sb_add(out, " ", 1);
        }
        pic_sb_add(out, args[i], strlen(args[i]));
    }
}

/* ${...} with a default: s is just past "${". Returns the length consumed, or 0. */
static size_t subst_default(pic_sbuf *out, const char *s, char *const *args, size_t n) {
    size_t k, num = 0, len = 0, d;
    const char *close;
    int all = 0;
    if (strncmp(s, "ARGUMENTS", 9) == 0) {
        len = 9;
        all = 1;
    } else if (s[0] == '@') {
        len = 1;
        all = 1;
    } else if ((len = digits(s, &num)) == 0) {
        return 0;
    }
    if (strncmp(s + len, ":-", 2) != 0 || !(close = strchr(s + len + 2, '}'))) {
        return 0;
    }
    k = len + 2;
    d = (size_t)(close - (s + k));
    if (all) {
        size_t before = out->len;
        add_args(out, args, n, 0, SIZE_MAX);
        if (out->len == before) {
            pic_sb_add(out, s + k, d);
        }
    } else if (num >= 1 && num <= n && args[num - 1][0]) {
        pic_sb_add(out, args[num - 1], strlen(args[num - 1]));
    } else {
        pic_sb_add(out, s + k, d);
    }
    return k + d + 1;
}

/* ${@:N} / ${@:N:L}: s is just past "${". Returns the length consumed, or 0. */
static size_t subst_slice(pic_sbuf *out, const char *s, char *const *args, size_t n) {
    size_t start, length = SIZE_MAX, k, v;
    if (strncmp(s, "@:", 2) != 0) {
        return 0;
    }
    k = 2;
    if ((v = digits(s + k, &start)) == 0) {
        return 0;
    }
    k += v;
    if (s[k] == ':') {
        size_t l;
        if ((v = digits(s + k + 1, &l)) == 0) {
            return 0;
        }
        length = l;
        k += 1 + v;
    }
    if (s[k] != '}') {
        return 0;
    }
    start = start > 0 ? start - 1 : 0;
    add_args(out, args, n, start, length);
    return k + 1;
}

char *pic_prompt_substitute(const char *content, char *const *args, size_t n) {
    pic_sbuf out = {0};
    for (const char *p = content; *p;) {
        size_t used = 0, num;
        if (*p != '$') {
            size_t run = strcspn(p, "$");
            pic_sb_add(&out, p, run);
            p += run;
            continue;
        }
        if (p[1] == '{') {
            used = subst_default(&out, p + 2, args, n);
            if (!used) {
                used = subst_slice(&out, p + 2, args, n);
            }
            if (used) {
                used += 2;
            }
        } else if (strncmp(p + 1, "ARGUMENTS", 9) == 0 || p[1] == '@') {
            add_args(&out, args, n, 0, SIZE_MAX);
            used = 1 + (p[1] == '@' ? 1 : 9);
        } else if ((used = digits(p + 1, &num)) != 0) {
            if (num >= 1 && num <= n) {
                pic_sb_add(&out, args[num - 1], strlen(args[num - 1]));
            }
            used += 1;
        }
        if (used) {
            p += used;
        } else {
            pic_sb_add(&out, p++, 1);
        }
    }
    return pic_sb_take(&out);
}

/* ---- loading ------------------------------------------------------------- */

char *pic_dup_n(const char *s, size_t n) {
    char *d = malloc(n + 1);
    if (d) {
        memcpy(d, s, n);
        d[n] = '\0';
    }
    return d;
}

/* The value of a top-level "key: value" line in the frontmatter y (malloc'd),
 * or NULL. Plain, 'single' and "double" quoted scalars, and | and > blocks. */
char *pic_front_value(const char *y, const char *key) {
    size_t klen = strlen(key);
    const char *line = y;
    while (*line) {
        const char *eol = line + strcspn(line, "\n"), *v;
        if (strncmp(line, key, klen) == 0 && line[klen] == ':' && (line[klen + 1] == ' ' || line + klen + 1 == eol)) {
            size_t n;
            v = line + klen + 1;
            while (v < eol && *v == ' ') {
                v++;
            }
            n = (size_t)(eol - v);
            if (n && (v[0] == '|' || v[0] == '>')) { /* a block: the indented lines after it */
                pic_sbuf b = {0};
                const char *l = *eol ? eol + 1 : eol;
                int first = 1;
                while (*l == ' ' || *l == '\t') {
                    const char *e = l + strcspn(l, "\n"), *t = l + strspn(l, " \t");
                    if (!first) {
                        pic_sb_add(&b, v[0] == '|' ? "\n" : " ", 1);
                    }
                    pic_sb_add(&b, t, (size_t)(e - t));
                    first = 0;
                    l = *e ? e + 1 : e;
                }
                return pic_sb_take(&b);
            }
            if (n >= 2 && (v[0] == '"' || v[0] == '\'') && v[n - 1] == v[0]) {
                return pic_dup_n(v + 1, n - 2);
            }
            if (n && (v[0] == '"' || v[0] == '\'')) {
                return NULL; /* not a string YAML would accept */
            }
            for (size_t i = 1; i < n; i++) { /* a plain scalar ends at " #" */
                if (v[i] == '#' && is_space(v[i - 1])) {
                    n = i;
                    break;
                }
            }
            while (n && is_space(v[n - 1])) {
                n--;
            }
            return pic_dup_n(v, n);
        }
        line = *eol ? eol + 1 : eol;
    }
    return NULL;
}

/* Pi's parseFrontmatter: the yaml between "---" and "\n---" (NULL when there is
 * none) and the trimmed body. text is normalised to \n and BOM-free, in place. */
void pic_front_split(char *text, char **yaml, char **body) {
    char *w = text, *r = text, *end, *b;
    size_t blen;
    if (strncmp(r, "\xEF\xBB\xBF", 3) == 0) {
        r += 3;
    }
    for (; *r; r++) {
        if (*r == '\r') {
            *w++ = '\n';
            if (r[1] == '\n') {
                r++;
            }
        } else {
            *w++ = *r;
        }
    }
    *w = '\0';
    *yaml = NULL;
    b = text;
    if (strncmp(text, "---", 3) == 0 && (end = strstr(text + 3, "\n---"))) {
        *end = '\0';
        *yaml = (size_t)(end - text) >= 4 ? text + 4 : end;
        b = end + 4;
    }
    while (*b && is_space(*b)) {
        b++;
    }
    blen = strlen(b);
    while (blen && is_space(b[blen - 1])) {
        b[--blen] = '\0';
    }
    *body = b;
}

static char *first_line_description(const char *body) {
    const char *l = body;
    while (*l) {
        const char *eol = l + strcspn(l, "\n"), *t = l;
        size_t chars = 0, cut = 0;
        while (t < eol && is_space(*t)) {
            t++;
        }
        if (t == eol) {
            l = *eol ? eol + 1 : eol;
            continue;
        }
        for (const char *c = l; c < eol; c++) { /* 60 characters, not bytes */
            if (((unsigned char)*c & 0xC0) != 0x80 && ++chars > 60) {
                cut = (size_t)(c - l);
                break;
            }
        }
        if (cut) {
            pic_sbuf b = {0};
            pic_sb_add(&b, l, cut);
            pic_sb_add(&b, "...", 3);
            return pic_sb_take(&b);
        }
        return pic_dup_n(l, (size_t)(eol - l));
    }
    return pic_dup_n("", 0);
}

static int prm_add_path(pic_prompts *p, const char *path, int project) {
    const char *slash = strrchr(path, '/'), *base = slash ? slash + 1 : path;
    char *raw, *yaml, *body, *name, *desc, *hint;
    size_t len, blen = strlen(base), nlen;
    pic_prompt *grown;
    if (!(raw = pic_input_read(path, TEMPLATE_MAX, 0, &len, NULL))) {
        return 0;
    }
    nlen = blen > 3 && strcmp(base + blen - 3, ".md") == 0 ? blen - 3 : blen;
    if (nlen == 0) {
        free(raw);
        return 0;
    }
    pic_front_split(raw, &yaml, &body);
    name = pic_dup_n(base, nlen);
    desc = yaml ? pic_front_value(yaml, "description") : NULL;
    if (!desc || !*desc) {
        free(desc);
        desc = first_line_description(body);
    }
    hint = yaml ? pic_front_value(yaml, "argument-hint") : NULL;
    if (!hint) {
        hint = pic_dup_n("", 0);
    }
    grown = realloc(p->v, (p->n + 1) * sizeof *p->v);
    if (!name || !desc || !hint || !grown) {
        free(name);
        free(desc);
        free(hint);
        if (grown) {
            p->v = grown;
        }
        free(raw);
        return -1;
    }
    p->v = grown;
    p->v[p->n].name = name;
    p->v[p->n].description = desc;
    p->v[p->n].hint = hint;
    p->v[p->n].body = pic_dup_n(body, strlen(body));
    p->v[p->n].path = pic_dup_n(path, strlen(path));
    p->v[p->n].project = project;
    free(raw);
    if (!p->v[p->n].body || !p->v[p->n].path) {
        free(p->v[p->n].body);
        free(p->v[p->n].path);
        free(name);
        free(desc);
        free(hint);
        return -1;
    }
    p->n++;
    return 0;
}

static int add_prompt(pic_prompts *p, const char *dir, const char *file, int project) {
    char path[4096];
    if (snprintf(path, sizeof path, "%s/%s", dir, file) >= (int)sizeof path) {
        return 0;
    }
    return prm_add_path(p, path, project);
}

typedef struct {
    char **names;
    size_t n, cap;
    int oom;
} prm_names_list;

static int prm_collect(void *ctx, const char *name) {
    prm_names_list *l = ctx;
    size_t len = strlen(name);
    if (len <= 3 || strcmp(name + len - 3, ".md") != 0) {
        return 0;
    }
    if (l->n == l->cap) {
        char **grown = realloc(l->names, (l->cap ? l->cap * 2 : 16) * sizeof *l->names);
        if (!grown) {
            l->oom = 1;
            return 1;
        }
        l->names = grown;
        l->cap = l->cap ? l->cap * 2 : 16;
    }
    if (!(l->names[l->n] = pic_dup_n(name, len))) {
        l->oom = 1;
        return 1;
    }
    l->n++;
    return 0;
}

static int prm_by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static int prm_load_dir(pic_prompts *p, const char *dir, int project) {
    prm_names_list l = {0};
    int rc = 0;
    (void)pic_platform_get()->input_list(dir, prm_collect, &l);
    if (l.oom) {
        rc = -1;
    }
    if (l.n > 1) { /* glibc: qsort's array may not be NULL, even empty */
        qsort(l.names, l.n, sizeof *l.names, prm_by_name);
    }
    for (size_t i = 0; i < l.n && rc == 0; i++) {
        rc = add_prompt(p, dir, l.names[i], project);
    }
    for (size_t i = 0; i < l.n; i++) {
        free(l.names[i]);
    }
    free(l.names);
    return rc;
}

static int prm_no_discover;
static const char *prm_extra[PIC_PROMPTS_EXTRA_MAX];
static size_t prm_nextra;

void pic_prompts_configure(int no_discover, const char *const *extra, size_t nextra) {
    prm_no_discover = no_discover ? 1 : 0;
    prm_nextra = nextra < PIC_PROMPTS_EXTRA_MAX ? nextra : PIC_PROMPTS_EXTRA_MAX;
    for (size_t i = 0; i < prm_nextra; i++) {
        prm_extra[i] = extra[i];
    }
}

static int prm_load_extra(pic_prompts *p, const char *path) {
    size_t len = 0;
    char *probe = pic_input_read(path, TEMPLATE_MAX, 0, &len, NULL);
    if (probe) {
        free(probe);
        return prm_add_path(p, path, 0);
    }
    return prm_load_dir(p, path, 0);
}

int pic_prompts_load(pic_prompts *p, const char *workspace, int project) {
    const char *home = getenv("HOME");
    char dir[4096];
    p->v = NULL;
    p->n = 0;
    if (!prm_no_discover) {
        if (home && *home && snprintf(dir, sizeof dir, "%s/.pic/prompts", home) < (int)sizeof dir && prm_load_dir(p, dir, 0) != 0) {
            goto fail;
        }
        if (project && snprintf(dir, sizeof dir, "%s/.pic/prompts", workspace) < (int)sizeof dir && prm_load_dir(p, dir, 1) != 0) {
            goto fail;
        }
    }
    for (size_t i = 0; i < prm_nextra; i++) {
        if (prm_load_extra(p, prm_extra[i]) != 0) {
            goto fail;
        }
    }
    return 0;
fail:
    pic_prompts_free(p);
    return -1;
}

void pic_prompts_free(pic_prompts *p) {
    for (size_t i = 0; i < p->n; i++) {
        free(p->v[i].name);
        free(p->v[i].description);
        free(p->v[i].hint);
        free(p->v[i].body);
        free(p->v[i].path);
    }
    free(p->v);
    p->v = NULL;
    p->n = 0;
}

const pic_prompt *pic_prompts_find(const pic_prompts *p, const char *name) {
    for (size_t i = 0; i < p->n; i++) {
        if (strcmp(p->v[i].name, name) == 0) {
            return &p->v[i];
        }
    }
    return NULL;
}

char *pic_prompts_expand(const pic_prompts *p, const char *text) {
    size_t nlen, n;
    char *name, *out;
    char **args;
    const pic_prompt *t;
    if (text[0] != '/') {
        return NULL;
    }
    for (nlen = 0; text[1 + nlen] && !is_space(text[1 + nlen]); nlen++) {
    }
    if (!nlen || !(name = pic_dup_n(text + 1, nlen))) {
        return NULL;
    }
    t = pic_prompts_find(p, name);
    free(name);
    if (!t) {
        return NULL;
    }
    text += 1 + nlen;
    while (is_space(*text)) {
        text++;
    }
    if (!(args = pic_prompt_args(text, &n))) {
        return NULL;
    }
    out = pic_prompt_substitute(t->body, args, n);
    pic_prompt_args_free(args, n);
    return out;
}

/* ---- listing ------------------------------------------------------------- */

void pic_json_str(FILE *out, const char *s) {
    fputc('"', out);
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            fprintf(out, "\\%c", c);
        } else if (c < 0x20) {
            fprintf(out, "\\u%04x", c);
        } else {
            fputc(c, out);
        }
    }
    fputc('"', out);
}

void pic_flat(FILE *out, const char *s) {
    for (; *s; s++) {
        fputc(*s == '\t' || *s == '\n' ? ' ' : *s, out);
    }
}

void pic_prompts_print(const pic_prompts *p, FILE *out, int json) {
    if (json) {
        fputc('[', out);
    }
    for (size_t i = 0; i < p->n; i++) {
        const pic_prompt *t = &p->v[i];
        const char *scope = t->project ? "project" : "user";
        if (json) {
            fputs(i ? ",\n{\"name\":" : "\n{\"name\":", out);
            pic_json_str(out, t->name);
            fprintf(out, ",\"scope\":\"%s\",\"argumentHint\":", scope);
            pic_json_str(out, t->hint);
            fputs(",\"description\":", out);
            pic_json_str(out, t->description);
            fputs(",\"path\":", out);
            pic_json_str(out, t->path);
            fputc('}', out);
        } else {
            fprintf(out, "%s\t%s\t", t->name, scope);
            pic_flat(out, t->hint);
            fputc('\t', out);
            pic_flat(out, t->description);
            fprintf(out, "\t%s\n", t->path);
        }
    }
    if (json) {
        fputs(p->n ? "\n]\n" : "]\n", out);
    }
}
