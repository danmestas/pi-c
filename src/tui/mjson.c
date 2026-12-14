/* A small JSON reader; see mjson.h. */
#include "tui/mjson.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_DEPTH 32

typedef struct {
    const char *p, *end;
    const char *msg; /* the first failure */
    int failed;
} rd;

static void mj_fail(rd *r, const char *msg)
{
    if (!r->failed)
        r->msg = msg;
    r->failed = 1;
}

static void ws(rd *r)
{
    while (r->p < r->end && (*r->p == ' ' || *r->p == '\t' || *r->p == '\n' || *r->p == '\r'))
        r->p++;
}

static mj *node(rd *r, mj_kind kind)
{
    mj *v = calloc(1, sizeof *v);
    if (!v)
        mj_fail(r, "out of memory");
    else
        v->kind = kind;
    return v;
}

void mj_free(mj *v)
{
    if (!v)
        return;
    for (size_t i = 0; i < v->n; i++) {
        mj_free(v->kids[i]);
        if (v->keys)
            free(v->keys[i]);
    }
    free(v->kids);
    free(v->keys);
    free(v->str);
    free(v);
}

static int hex4(const char *p, unsigned *out)
{
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        v <<= 4;
        if (c >= '0' && c <= '9')
            v |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f')
            v |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F')
            v |= (unsigned)(c - 'A' + 10);
        else
            return -1;
    }
    *out = v;
    return 0;
}

static size_t utf8_put(char *o, uint32_t cp)
{
    if (cp < 0x80) {
        o[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        o[0] = (char)(0xC0 | (cp >> 6));
        o[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        o[0] = (char)(0xE0 | (cp >> 12));
        o[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        o[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    o[0] = (char)(0xF0 | (cp >> 18));
    o[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    o[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    o[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* A string at *p == '"': malloc'd, unescaped. */
static char *string(rd *r)
{
    char *out = malloc((size_t)(r->end - r->p) + 1);
    size_t n = 0;
    if (!out) {
        mj_fail(r, "out of memory");
        return NULL;
    }
    r->p++;
    while (r->p < r->end && *r->p != '"') {
        unsigned char c = (unsigned char)*r->p++;
        if (c < 0x20) {
            mj_fail(r, "control character in a string");
            break;
        }
        if (c != '\\') {
            out[n++] = (char)c;
            continue;
        }
        if (r->p >= r->end) {
            break;
        }
        c = (unsigned char)*r->p++;
        switch (c) {
        case '"': case '\\': case '/': out[n++] = (char)c; break;
        case 'b': out[n++] = '\b'; break;
        case 'f': out[n++] = '\f'; break;
        case 'n': out[n++] = '\n'; break;
        case 'r': out[n++] = '\r'; break;
        case 't': out[n++] = '\t'; break;
        case 'u': {
            unsigned cp, lo;
            if (r->end - r->p < 4 || hex4(r->p, &cp) != 0) {
                mj_fail(r, "bad \\u escape");
                break;
            }
            r->p += 4;
            if (cp >= 0xD800 && cp < 0xDC00 && r->end - r->p >= 6 && r->p[0] == '\\' && r->p[1] == 'u' &&
                hex4(r->p + 2, &lo) == 0 && lo >= 0xDC00 && lo < 0xE000) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                r->p += 6;
            } else if (cp >= 0xD800 && cp < 0xE000) {
                cp = 0xFFFD;
            }
            n += utf8_put(out + n, cp);
            break;
        }
        default: mj_fail(r, "bad escape"); break;
        }
        if (r->failed)
            break;
    }
    if (r->failed || r->p >= r->end) {
        mj_fail(r, "unterminated string");
        free(out);
        return NULL;
    }
    r->p++;
    out[n] = '\0';
    return out;
}

static int mj_push(rd *r, mj *parent, mj *kid, char *key)
{
    mj **k = realloc(parent->kids, (parent->n + 1) * sizeof *k);
    if (!k) {
        mj_fail(r, "out of memory");
        return -1;
    }
    parent->kids = k;
    if (parent->kind == MJ_OBJ) {
        char **ks = realloc(parent->keys, (parent->n + 1) * sizeof *ks);
        if (!ks) {
            mj_fail(r, "out of memory");
            return -1;
        }
        parent->keys = ks;
        ks[parent->n] = key;
    }
    k[parent->n++] = kid;
    return 0;
}

static mj *value(rd *r, int depth);

static mj *container(rd *r, int depth, mj_kind kind)
{
    char close = kind == MJ_ARR ? ']' : '}';
    mj *v = node(r, kind);
    if (!v)
        return NULL;
    r->p++;
    ws(r);
    if (r->p < r->end && *r->p == close) {
        r->p++;
        return v;
    }
    while (!r->failed) {
        char *key = NULL;
        mj *kid;
        ws(r);
        if (kind == MJ_OBJ) {
            if (r->p >= r->end || *r->p != '"') {
                mj_fail(r, "expected a key");
                break;
            }
            if (!(key = string(r)))
                break;
            ws(r);
            if (r->p >= r->end || *r->p != ':') {
                free(key);
                mj_fail(r, "expected ':'");
                break;
            }
            r->p++;
        }
        kid = value(r, depth + 1);
        if (!kid || mj_push(r, v, kid, key) != 0) {
            mj_free(kid);
            free(key);
            break;
        }
        ws(r);
        if (r->p < r->end && *r->p == ',') {
            r->p++;
            continue;
        }
        if (r->p < r->end && *r->p == close) {
            r->p++;
            return v;
        }
        mj_fail(r, kind == MJ_ARR ? "expected ',' or ']'" : "expected ',' or '}'");
    }
    mj_free(v);
    return NULL;
}

static mj *value(rd *r, int depth)
{
    mj *v;
    ws(r);
    if (r->p >= r->end) {
        mj_fail(r, "unexpected end");
        return NULL;
    }
    if (depth > MAX_DEPTH) {
        mj_fail(r, "nested too deeply");
        return NULL;
    }
    switch (*r->p) {
    case '{': return container(r, depth, MJ_OBJ);
    case '[': return container(r, depth, MJ_ARR);
    case '"':
        if (!(v = node(r, MJ_STR)))
            return NULL;
        if (!(v->str = string(r))) {
            mj_free(v);
            return NULL;
        }
        return v;
    default: break;
    }
    if (r->end - r->p >= 4 && memcmp(r->p, "true", 4) == 0) {
        r->p += 4;
        if ((v = node(r, MJ_BOOL)))
            v->num = 1;
        return v;
    }
    if (r->end - r->p >= 5 && memcmp(r->p, "false", 5) == 0) {
        r->p += 5;
        return node(r, MJ_BOOL);
    }
    if (r->end - r->p >= 4 && memcmp(r->p, "null", 4) == 0) {
        r->p += 4;
        return node(r, MJ_NULL);
    }
    if (*r->p == '-' || (*r->p >= '0' && *r->p <= '9')) {
        char buf[64], *e;
        const char *p = r->p;
        size_t n;
        if (*p == '-')
            p++;
        if (p < r->end && *p == '0') {
            p++;
            if (p < r->end && *p >= '0' && *p <= '9') {
                mj_fail(r, "bad number");
                return NULL;
            }
        } else if (p < r->end && *p >= '1' && *p <= '9') {
            p++;
            while (p < r->end && *p >= '0' && *p <= '9')
                p++;
        } else {
            mj_fail(r, "bad number");
            return NULL;
        }
        if (p < r->end && *p == '.') {
            p++;
            if (p >= r->end || *p < '0' || *p > '9') {
                mj_fail(r, "bad number");
                return NULL;
            }
            while (p < r->end && *p >= '0' && *p <= '9')
                p++;
        }
        if (p < r->end && (*p == 'e' || *p == 'E')) {
            p++;
            if (p < r->end && (*p == '+' || *p == '-'))
                p++;
            if (p >= r->end || *p < '0' || *p > '9') {
                mj_fail(r, "bad number");
                return NULL;
            }
            while (p < r->end && *p >= '0' && *p <= '9')
                p++;
        }
        n = (size_t)(p - r->p);
        if (n >= sizeof buf) {
            mj_fail(r, "bad number");
            return NULL;
        }
        memcpy(buf, r->p, n);
        buf[n] = '\0';
        if (!(v = node(r, MJ_NUM)))
            return NULL;
        v->num = strtod(buf, &e);
        if (e == buf || *e) {
            mj_free(v);
            mj_fail(r, "bad number");
            return NULL;
        }
        r->p += n;
        return v;
    }
    mj_fail(r, "unexpected character");
    return NULL;
}

mj *mj_parse(const char *s, size_t n, char *err, size_t errcap)
{
    rd r = {s, s + n, NULL, 0};
    mj *v;
    if (n >= 3 && memcmp(s, "\xEF\xBB\xBF", 3) == 0)
        r.p += 3;
    v = value(&r, 0);
    if (v) {
        ws(&r);
        if (r.p < r.end) {
            mj_free(v);
            v = NULL;
            mj_fail(&r, "extra text after the document");
        }
    }
    if (err && errcap)
        (void)snprintf(err, errcap, "%s at byte %zu", v ? "" : r.msg ? r.msg : "invalid JSON", (size_t)(r.p - s));
    if (v && err && errcap)
        err[0] = '\0';
    return v;
}

const mj *mj_get(const mj *obj, const char *key)
{
    const mj *found = NULL;
    if (!obj || obj->kind != MJ_OBJ)
        return NULL;
    for (size_t i = 0; i < obj->n; i++)
        if (strcmp(obj->keys[i], key) == 0)
            found = obj->kids[i];
    return found;
}
