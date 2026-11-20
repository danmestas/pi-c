/* Gitignore-style patterns (see ignore.h). */
#include <stdlib.h>
#include <string.h>

#include "ignore.h"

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
    if (r->anchored) {
        return glob(r->pat, path);
    }
    base = strrchr(path, '/');
    return glob(r->pat, base ? base + 1 : path);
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
        int dir, ignored = 0;
        if (end < len && rel[end] != '/') {
            continue;
        }
        memcpy(path, rel, end);
        path[end] = '\0';
        dir = end < len || isdir;
        for (size_t i = 0; i < ig->n; i++) {
            if (rule_hits(&ig->v[i], path, dir)) {
                ignored = !ig->v[i].negated;
            }
        }
        if (ignored) {
            return 1;
        }
    }
    return 0;
}
