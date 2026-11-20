/* Gitignore-style patterns (see ignore.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ignore.h"
#include "input.h"
#include "sqlite3.h"

const char *const pic_ignore_names[PIC_IGNORE_NAMES] = {".gitignore", ".ignore", ".fdignore", ".zitignore", ".fslignore"};
const char *const pic_ignore_settings[PIC_IGNORE_SETTINGS] = {".fossil-settings/ignore-glob", ".zit-settings/ignore-glob"};

/* Wildcards never cross '/', except "**": "**" + "/" matches zero or more
 * folders, a trailing "**" matches everything below. */
static int glob(const char *p, const char *s) {
    for (; *p; p++, s++) {
        if (*p == '*' && p[1] == '*' && (p[2] == '/' || p[2] == '\0')) {
            if (p[2] == '\0') {
                return 1;
            }
            p += 3;
            for (;; s++) {
                if (glob(p, s)) {
                    return 1;
                }
                if (!(s = strchr(s, '/'))) {
                    return 0;
                }
            }
        }
        if (*p == '*') {
            while (p[1] == '*') {
                p++;
            }
            for (p++;; s++) {
                if (glob(p, s)) {
                    return 1;
                }
                if (!*s || *s == '/') {
                    return 0;
                }
            }
        }
        if (!*s) {
            return 0;
        }
        if (*p == '?') {
            if (*s == '/') {
                return 0;
            }
        } else if (*p == '[') {
            const char *q = p + 1;
            int neg = (*q == '!' || *q == '^'), hit = 0, first = 1;
            q += neg;
            for (; *q && (*q != ']' || first); q++, first = 0) {
                char lo = *q;
                if (lo == '\\' && q[1]) {
                    lo = *++q;
                }
                if (q[1] == '-' && q[2] && q[2] != ']') {
                    hit |= (*s >= lo && *s <= q[2]);
                    q += 2;
                } else {
                    hit |= (*s == lo);
                }
            }
            if (!*q) { /* no closing bracket: a literal '[' */
                if (*s != '[') {
                    return 0;
                }
            } else {
                if (*s == '/' || hit == neg) {
                    return 0;
                }
                p = q;
            }
        } else {
            if (*p == '\\' && p[1]) {
                p++;
            }
            if (*p != *s) {
                return 0;
            }
        }
    }
    return *s == '\0';
}

static int rule_hits(const pic_ignore_rule *r, const char *path, int isdir) {
    const char *base;
    if (r->dir_only && !isdir) {
        return 0;
    }
    if (r->fossil) { /* the prefix is literal; the rest is SQLite GLOB, '*' crossing '/' */
        return strncmp(path, r->pat, r->plen) == 0 && sqlite3_strglob(r->pat + r->plen, path + r->plen) == 0;
    }
    if (r->anchored) {
        return glob(r->pat, path);
    }
    base = strrchr(path, '/');
    return glob(r->pat, base ? base + 1 : path);
}

static int push_rule(pic_ignore *ig, pic_ignore_rule r) {
    if (ig->n == ig->cap) {
        pic_ignore_rule *grown = realloc(ig->v, (ig->cap ? ig->cap * 2 : 16) * sizeof *grown);
        if (!grown) {
            free(r.pat);
            return -1;
        }
        ig->v = grown;
        ig->cap = ig->cap ? ig->cap * 2 : 16;
    }
    ig->v[ig->n++] = r;
    return 0;
}

static int is_sep(char c) { return c == ',' || c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

/* Fossil's dialect: patterns split on commas and white space; "..." keeps
 * spaces and commas inside one pattern. */
int pic_ignore_add_glob(pic_ignore *ig, const char *text, size_t len, const char *prefix) {
    size_t plen = strlen(prefix), at = 0;
    while (at < len) {
        size_t n = 0;
        const char *p;
        pic_ignore_rule r = {0};
        while (at < len && is_sep(text[at])) {
            at++;
        }
        if (at >= len) {
            break;
        }
        if (text[at] == '"') {
            p = text + ++at;
            while (at + n < len && p[n] != '"') {
                n++;
            }
            at += n + (at + n < len);
        } else {
            p = text + at;
            while (at + n < len && !is_sep(p[n])) {
                n++;
            }
            at += n;
        }
        if (n > 1 && p[n - 1] == '/') {
            r.dir_only = 1;
            n--;
        }
        if (!n) {
            continue;
        }
        r.fossil = 1;
        r.plen = plen;
        if (!(r.pat = malloc(plen + n + 1))) {
            return -1;
        }
        memcpy(r.pat, prefix, plen);
        memcpy(r.pat + plen, p, n);
        r.pat[plen + n] = '\0';
        if (push_rule(ig, r) != 0) {
            return -1;
        }
    }
    return 0;
}

int pic_ignore_add_named(pic_ignore *ig, const char *name, const char *text, size_t len, const char *prefix) {
    return strcmp(name, ".fslignore") == 0 ? pic_ignore_add_glob(ig, text, len, prefix)
                                           : pic_ignore_add(ig, text, len, prefix);
}

int pic_ignore_load_dir(pic_ignore *ig, const char *dir, const char *rel, int root) {
    char path[4096], pre[4096];
    int rc = 0;
    if (snprintf(pre, sizeof pre, "%s%s", rel, *rel ? "/" : "") >= (int)sizeof pre) {
        return 0;
    }
    for (size_t i = 0; i < PIC_IGNORE_NAMES + (root ? PIC_IGNORE_SETTINGS : 0) && rc == 0; i++) {
        int settings = i >= PIC_IGNORE_NAMES;
        const char *name = settings ? pic_ignore_settings[i - PIC_IGNORE_NAMES] : pic_ignore_names[i];
        size_t len;
        char *txt;
        if (snprintf(path, sizeof path, "%s/%s", dir, name) >= (int)sizeof path) {
            continue;
        }
        if ((txt = pic_input_read(path, PIC_IGNORE_MAX, 0, &len, NULL))) {
            rc = settings ? pic_ignore_add_glob(ig, txt, len, "") : pic_ignore_add_named(ig, name, txt, len, pre);
            free(txt);
        }
    }
    return rc;
}

int pic_ignore_add(pic_ignore *ig, const char *text, size_t len, const char *prefix) {
    size_t plen = strlen(prefix), at = 0;
    while (at < len) {
        const char *line = text + at;
        size_t n = 0;
        pic_ignore_rule r = {0};
        const char *body;
        while (at + n < len && line[n] != '\n') {
            n++;
        }
        at += n + 1;
        if (n && line[n - 1] == '\r') {
            n--;
        }
        while (n && (line[n - 1] == ' ' || line[n - 1] == '\t') && !(n > 1 && line[n - 2] == '\\')) {
            n--;
        }
        if (!n || (line[0] == '#')) {
            continue;
        }
        body = line;
        if (body[0] == '!') {
            r.negated = 1;
            body++;
            n--;
        } else if (body[0] == '\\' && n > 1 && body[1] == '!') {
            body++;
            n--;
        }
        if (n && body[0] == '/') {
            body++;
            n--;
        }
        if (n && body[n - 1] == '/') {
            r.dir_only = 1;
            n--;
        }
        if (!n) {
            continue;
        }
        r.anchored = plen > 0 || memchr(body, '/', n) != NULL;
        if (!(r.pat = malloc(plen + n + 1))) {
            return -1;
        }
        memcpy(r.pat, prefix, plen);
        memcpy(r.pat + plen, body, n);
        r.pat[plen + n] = '\0';
        if (push_rule(ig, r) != 0) {
            return -1;
        }
    }
    return 0;
}

void pic_ignore_truncate(pic_ignore *ig, size_t n) {
    while (ig->n > n) {
        free(ig->v[--ig->n].pat);
    }
}

void pic_ignore_free(pic_ignore *ig) {
    pic_ignore_truncate(ig, 0);
    free(ig->v);
    ig->v = NULL;
    ig->cap = 0;
}

int pic_ignore_ignored(const pic_ignore *ig, const char *rel, int isdir) {
    char path[4096];
    size_t len = strlen(rel);
    if (len >= sizeof path) {
        return 0;
    }
    /* Each prefix of REL, outermost first: an ignored folder hides its contents. */
    for (size_t end = 1; end <= len; end++) {
        int dir, ignored = 0, fossil = 0;
        if (end < len && rel[end] != '/') {
            continue;
        }
        memcpy(path, rel, end);
        path[end] = '\0';
        dir = end < len || isdir;
        for (size_t i = 0; i < ig->n; i++) {
            if (rule_hits(&ig->v[i], path, dir)) {
                if (ig->v[i].fossil) {
                    fossil = 1; /* no negation: any match ignores */
                } else {
                    ignored = !ig->v[i].negated;
                }
            }
        }
        if (ignored || fossil) {
            return 1;
        }
    }
    return 0;
}
