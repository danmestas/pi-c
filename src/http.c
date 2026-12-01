/* HTTP/1.1 client for one POST per connection (Connection: close). The
 * parser is strict where leniency invites request smuggling or silent
 * corruption: no header folding, no Transfer-Encoding other than chunked,
 * no Content-Length beside chunked, no compressed bodies. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "http.h"

#define HEADERS_MAX (64u * 1024u)

enum { S_STATUS, S_HEADER, S_BODY_LEN, S_BODY_CLOSE, S_CHUNK_SIZE, S_CHUNK_DATA, S_CHUNK_END, S_TRAILER, S_DONE, S_FAILED };

static int http_fail(pic_http_resp *r, const char *fmt, ...) {
    va_list ap;
    if (r->state != S_FAILED) {
        va_start(ap, fmt);
        (void)vsnprintf(r->err, sizeof r->err, fmt, ap);
        va_end(ap);
        r->state = S_FAILED;
    }
    return -1;
}

void pic_http_resp_init(pic_http_resp *r, pic_http_body_fn body_fn, void *ctx) {
    memset(r, 0, sizeof *r);
    r->state = S_STATUS;
    r->on_body = body_fn;
    r->ctx = ctx;
}

int pic_http_done(const pic_http_resp *r) { return r->state == S_DONE; }

static void copy_value(char *dst, size_t cap, const char *v, size_t n) {
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(dst, v, n);
    dst[n] = '\0';
}

static int parse_status(pic_http_resp *r, const char *l, size_t n) {
    if (n < 12 || memcmp(l, "HTTP/1.", 7) != 0 || (l[7] != '0' && l[7] != '1') || l[8] != ' ' ||
        !isdigit((unsigned char)l[9]) || !isdigit((unsigned char)l[10]) || !isdigit((unsigned char)l[11]) ||
        (n > 12 && l[12] != ' ')) {
        return http_fail(r, "malformed status line");
    }
    r->status = (l[9] - '0') * 100 + (l[10] - '0') * 10 + (l[11] - '0');
    if (r->status < 100) {
        return http_fail(r, "malformed status line");
    }
    r->chunked = r->has_length = 0;
    r->remaining = 0;
    r->state = S_HEADER;
    return 0;
}

static int is_tchar(char c) { return isalnum((unsigned char)c) || (c != '\0' && strchr("!#$%&'*+-.^_`|~", c)); }

/* Whether a header's name carries rate-limit or quota information ("ratelimit"
 * anywhere or an "x-codex-" prefix, any case). */
static int has_ratelimit(const char *name, size_t n) {
    if (n >= 8 && strncasecmp(name, "x-codex-", 8) == 0) {
        return 1;
    }
    for (size_t i = 0; i + 9 <= n; i++) {
        if (strncasecmp(name + i, "ratelimit", 9) == 0) {
            return 1;
        }
    }
    return 0;
}

static int parse_header(pic_http_resp *r, const char *l, size_t n) {
    const char *colon = memchr(l, ':', n), *v;
    size_t name_len, vn;
    if (l[0] == ' ' || l[0] == '\t') {
        return http_fail(r, "folded header line");
    }
    if (!colon || colon == l) {
        return http_fail(r, "malformed header line");
    }
    name_len = (size_t)(colon - l);
    for (size_t i = 0; i < name_len; i++) {
        if (!is_tchar(l[i])) {
            return http_fail(r, "malformed header name");
        }
    }
    v = colon + 1;
    vn = n - name_len - 1;
    while (vn > 0 && (*v == ' ' || *v == '\t')) {
        v++, vn--;
    }
    while (vn > 0 && (v[vn - 1] == ' ' || v[vn - 1] == '\t')) {
        vn--;
    }
#define IS(name) (name_len == sizeof(name) - 1 && strncasecmp(l, name, name_len) == 0)
    if (IS("transfer-encoding")) {
        if (vn != 7 || strncasecmp(v, "chunked", 7) != 0) {
            return http_fail(r, "unsupported transfer encoding");
        }
        r->chunked = 1;
    } else if (IS("content-length")) {
        unsigned long long len = 0;
        if (vn == 0) {
            return http_fail(r, "malformed content length");
        }
        for (size_t i = 0; i < vn; i++) {
            if (!isdigit((unsigned char)v[i]) || len > (~0ull - 9) / 10) {
                return http_fail(r, "malformed content length");
            }
            len = len * 10 + (unsigned)(v[i] - '0');
        }
        if (r->has_length && len != r->remaining) {
            return http_fail(r, "conflicting content lengths");
        }
        r->has_length = 1;
        r->remaining = len;
    } else if (IS("content-encoding")) {
        if (r->gzip_ok && vn == 4 && strncasecmp(v, "gzip", 4) == 0) {
            r->gzip = 1; /* the caller asked for it and inflates the body itself */
        } else if (vn != 8 || strncasecmp(v, "identity", 8) != 0) {
            return http_fail(r, "compressed response bodies are not supported");
        }
    } else if (IS("retry-after")) {
        copy_value(r->retry_after, sizeof r->retry_after, v, vn);
    } else if (IS("request-id")) {
        copy_value(r->request_id, sizeof r->request_id, v, vn);
    } else if (IS("content-type")) {
        copy_value(r->content_type, sizeof r->content_type, v, vn);
    } else if (IS("etag")) {
        copy_value(r->etag, sizeof r->etag, v, vn);
    } else if (IS("last-modified")) {
        copy_value(r->last_modified, sizeof r->last_modified, v, vn);
    } else if (has_ratelimit(l, name_len)) {
        size_t have = strlen(r->ratelimit);
        if (have + name_len + vn + 3 < sizeof r->ratelimit) {
            for (size_t i = 0; i < name_len; i++) {
                r->ratelimit[have++] = (char)tolower((unsigned char)l[i]);
            }
            r->ratelimit[have++] = ':';
            r->ratelimit[have++] = ' ';
            memcpy(r->ratelimit + have, v, vn);
            have += vn;
            r->ratelimit[have++] = '\n';
            r->ratelimit[have] = '\0';
        }
    } else if (IS("pic-peer")) {
        copy_value(r->peer, sizeof r->peer, v, vn);
    } else if (IS("www-authenticate")) {
        if (!r->www_authenticate[0]) {
            copy_value(r->www_authenticate, sizeof r->www_authenticate, v, vn);
        } else {
            size_t have = strlen(r->www_authenticate);
            if (have + 2 < sizeof r->www_authenticate) {
                r->www_authenticate[have++] = ',';
                r->www_authenticate[have++] = ' ';
                copy_value(r->www_authenticate + have, sizeof r->www_authenticate - have, v, vn);
            }
        }
    } else if (r->want && name_len == strlen(r->want) && strncasecmp(l, r->want, name_len) == 0) {
        copy_value(r->wanted, sizeof r->wanted, v, vn);
    }
#undef IS
    return 0;
}

static int headers_done(pic_http_resp *r) {
    if (r->status >= 100 && r->status < 200) {
        if (r->status == 101) {
            return http_fail(r, "unexpected protocol switch");
        }
        r->state = S_STATUS; /* an interim response; the real one follows */
        return 0;
    }
    if (r->chunked && r->has_length) {
        return http_fail(r, "both chunked encoding and a content length");
    }
    if (r->status == 204 || r->status == 304) {
        r->state = S_DONE;
    } else if (r->chunked) {
        r->state = S_CHUNK_SIZE;
    } else if (r->has_length) {
        r->state = r->remaining == 0 ? S_DONE : S_BODY_LEN;
    } else {
        r->state = S_BODY_CLOSE;
    }
    return r->on_head ? r->on_head(r->ctx, r) : 0;
}

static int parse_chunk_size(pic_http_resp *r, const char *l, size_t n) {
    unsigned long long size = 0;
    size_t i = 0;
    for (; i < n && isxdigit((unsigned char)l[i]); i++) {
        int d = isdigit((unsigned char)l[i]) ? l[i] - '0' : (tolower((unsigned char)l[i]) - 'a' + 10);
        if (size > (~0ull >> 4)) {
            return http_fail(r, "chunk size overflows");
        }
        size = size * 16 + (unsigned)d;
    }
    if (i == 0 || (i < n && l[i] != ';' && l[i] != ' ' && l[i] != '\t')) {
        return http_fail(r, "malformed chunk size");
    }
    r->remaining = size;
    r->state = size == 0 ? S_TRAILER : S_CHUNK_DATA;
    return 0;
}

/* A complete line (CR stripped) in the current line state. */
static int line_done(pic_http_resp *r) {
    const char *l = r->line;
    size_t n = r->line_len;
    switch (r->state) {
    case S_STATUS:
        return parse_status(r, l, n);
    case S_HEADER:
        return n == 0 ? headers_done(r) : parse_header(r, l, n);
    case S_CHUNK_SIZE:
        return parse_chunk_size(r, l, n);
    case S_CHUNK_END:
        if (n != 0) {
            return http_fail(r, "chunk data is longer than its size");
        }
        r->state = S_CHUNK_SIZE;
        return 0;
    case S_TRAILER:
        if (n == 0) {
            r->state = S_DONE;
        }
        return 0;
    default:
        return http_fail(r, "internal parser state");
    }
}

static int body(pic_http_resp *r, const char *bytes, size_t n) {
    r->body_started = 1;
    return r->on_body ? r->on_body(r->ctx, bytes, n) : 0;
}

int pic_http_feed(pic_http_resp *r, const char *bytes, size_t n) {
    size_t i = 0;
    while (i < n) {
        int rc;
        switch (r->state) {
        case S_FAILED:
            return -1;
        case S_DONE:
            return http_fail(r, "bytes after the end of the response");
        case S_BODY_CLOSE:
            return body(r, bytes + i, n - i);
        case S_BODY_LEN:
        case S_CHUNK_DATA: {
            size_t take = n - i;
            if ((unsigned long long)take > r->remaining) {
                take = (size_t)r->remaining;
            }
            r->remaining -= take;
            if (r->remaining == 0) {
                r->state = r->state == S_BODY_LEN ? S_DONE : S_CHUNK_END;
            }
            rc = body(r, bytes + i, take);
            i += take;
            if (rc != 0) {
                return rc;
            }
            continue;
        }
        default:
            break;
        }
        /* A line-oriented state. */
        if (bytes[i] == '\n') {
            if (r->line_len > 0 && r->line[r->line_len - 1] == '\r') {
                r->line_len--;
            }
            r->line[r->line_len] = '\0';
            rc = line_done(r);
            r->line_len = 0;
            if (rc != 0) {
                return rc;
            }
        } else {
            if (r->line_len + 1 >= sizeof r->line) {
                return http_fail(r, "response line is too long");
            }
            if (r->state == S_STATUS || r->state == S_HEADER || r->state == S_TRAILER) {
                if (++r->header_bytes > HEADERS_MAX) {
                    return http_fail(r, "response headers exceed %u bytes", HEADERS_MAX);
                }
            }
            r->line[r->line_len++] = bytes[i];
        }
        i++;
    }
    return 0;
}

int pic_http_end(pic_http_resp *r) {
    if (r->state == S_BODY_CLOSE) {
        r->state = S_DONE;
    }
    if (r->state == S_DONE) {
        return 0;
    }
    return r->state == S_FAILED ? -1 : http_fail(r, "the connection ended before the response was complete");
}

/* ---- the request ------------------------------------------------------------- */

static void wipe(char *p, size_t n) {
    volatile char *v = p;
    while (n--) {
        *v++ = 0;
    }
}

/* Splits https://host[:port]/path or https://host[:port]?query (host may be a bracketed IPv6
 * address, kept without the brackets). Rejects fragments (#), userinfo (@) and invalid hosts.
 * 0 or -1. */
static int parse_url(const char *url, int *tls, char *host, size_t hcap, int *port, const char **path) {
    const char *h, *end, *colon;
    size_t hn;
    if (strchr(url, '#')) {
        return -1;
    }
    if (strncmp(url, "https://", 8) == 0) {
        *tls = 1, *port = 443, h = url + 8;
    } else if (strncmp(url, "http://", 7) == 0) {
        *tls = 0, *port = 80, h = url + 7;
    } else {
        return -1;
    }
    end = h + strcspn(h, "/?");
    if (*end == '\0') {
        return -1;
    }
    if (memchr(h, '@', (size_t)(end - h)) || memchr(h, '\\', (size_t)(end - h))) {
        return -1;
    }
    if (*h == '[') {
        const char *close = memchr(h + 1, ']', (size_t)(end - h - 1));
        int has_colon = 0;
        if (!close || close == h + 1 || (close[1] != ':' && close + 1 != end)) {
            return -1;
        }
        for (const char *c = h + 1; c < close; c++) {
            if (*c == ':') {
                has_colon = 1;
            } else if (!isxdigit((unsigned char)*c) && *c != '.') {
                return -1;
            }
        }
        if (!has_colon) {
            return -1;
        }
        colon = close[1] == ':' ? close + 1 : NULL;
        hn = (size_t)(close - h - 1);
        h++;
    } else {
        if (memchr(h, '[', (size_t)(end - h)) || memchr(h, ']', (size_t)(end - h))) {
            return -1;
        }
        colon = memchr(h, ':', (size_t)(end - h));
        hn = (size_t)((colon ? colon : end) - h);
    }
    if (hn == 0 || hn >= hcap) {
        return -1;
    }
    memcpy(host, h, hn);
    host[hn] = '\0';
    if (colon) {
        char *stop;
        long p;
        if (colon + 1 == end || !isdigit((unsigned char)colon[1])) {
            return -1;
        }
        p = strtol(colon + 1, &stop, 10);
        if (stop != end || p < 1 || p > 65535) {
            return -1;
        }
        *port = (int)p;
    }
    *path = end;
    return 0;
}

static int request(pic_net *net, const char *method, const char *url, const char *const *headers, size_t nheaders,
                   const char *body_bytes, size_t body_len, pic_http_resp *r, int idle_seconds, int deadline_seconds,
                   char *err, size_t errcap) {
    char host[256], hostline[300], *req, buf[16384];
    const char *path, *slash;
    int tls, port, rc = -1, typed = 0, encoded = 0;
    size_t cap = 514 + strlen(url), len;
    if (parse_url(url, &tls, host, sizeof host, &port, &path) != 0) {
        (void)snprintf(err, errcap, "unsupported URL");
        return -1;
    }
    slash = path[0] == '?' ? "/" : "";
    /* The Host header: the name as the URL had it, with the port when it is not the scheme's own. */
    (void)snprintf(hostline, sizeof hostline, strchr(host, ':') ? "[%s]" : "%s", host);
    if (port != (tls ? 443 : 80)) {
        size_t hl = strlen(hostline);
        (void)snprintf(hostline + hl, sizeof hostline - hl, ":%d", port);
    }
    for (size_t i = 0; i < nheaders; i++) {
        cap += strlen(headers[i]) + 2;
    }
    req = malloc(cap);
    if (!req) {
        (void)snprintf(err, errcap, "out of memory");
        return -1;
    }
    for (size_t i = 0; i < nheaders; i++) {
        typed = typed || strncasecmp(headers[i], "Content-Type:", 13) == 0;
        encoded = encoded || strncasecmp(headers[i], "Accept-Encoding:", 16) == 0;
    }
    len = body_bytes ? (size_t)snprintf(req, cap,
                                        "%s %s%s HTTP/1.1\r\nHost: %s\r\n%s"
                                        "Content-Length: %zu\r\n%sConnection: close\r\n",
                                        method, slash, path, hostline, typed ? "" : "Content-Type: application/json\r\n",
                                        body_len, encoded ? "" : "Accept-Encoding: identity\r\n")
                     : (size_t)snprintf(req, cap,
                                        "%s %s%s HTTP/1.1\r\nHost: %s\r\n%sConnection: close\r\n",
                                        method, slash, path, hostline, encoded ? "" : "Accept-Encoding: identity\r\n");
    for (size_t i = 0; i < nheaders; i++) {
        size_t hl = strlen(headers[i]);
        memcpy(req + len, headers[i], hl);
        memcpy(req + len + hl, "\r\n", 2);
        len += hl + 2;
    }
    memcpy(req + len, "\r\n", 2);
    len += 2;
    if (pic_net_connect(net, host, port, tls, idle_seconds, deadline_seconds) != 0 ||
        pic_net_write(net, req, len) != 0 || (body_bytes && pic_net_write(net, body_bytes, body_len) != 0)) {
        (void)snprintf(err, errcap, "%s", pic_net_error(net));
        goto out;
    }
    while (!pic_http_done(r)) {
        long got = pic_net_read(net, buf, sizeof buf);
        int frc;
        if (got < 0) {
            (void)snprintf(err, errcap, "%s", pic_net_error(net));
            goto out;
        }
        if (got == 0) {
            if (pic_http_end(r) != 0) {
                (void)snprintf(err, errcap, "%s", r->err);
                goto out;
            }
            break;
        }
        frc = pic_http_feed(r, buf, (size_t)got);
        if (frc != 0) {
            (void)snprintf(err, errcap, "%s", frc < 0 ? r->err : "the response was stopped by its reader");
            goto out;
        }
    }
    rc = 0;
out:
    wipe(req, cap); /* it held the credentials */
    free(req);
    pic_net_close(net);
    return rc;
}

int pic_http_post(pic_net *net, const char *url, const char *const *headers, size_t nheaders, const char *body_bytes,
                  size_t body_len, pic_http_resp *r, int idle_seconds, int deadline_seconds, char *err, size_t errcap) {
    return request(net, "POST", url, headers, nheaders, body_bytes ? body_bytes : "", body_len, r, idle_seconds,
                   deadline_seconds, err, errcap);
}

int pic_http_request(pic_net *net, const char *method, const char *url, const char *const *headers, size_t nheaders,
                     const char *body_bytes, size_t body_len, pic_http_resp *r, int idle_seconds, int deadline_seconds,
                     char *err, size_t errcap) {
    return request(net, method, url, headers, nheaders, body_bytes, body_len, r, idle_seconds, deadline_seconds, err,
                   errcap);
}

int pic_http_get(pic_net *net, const char *url, const char *const *headers, size_t nheaders, pic_http_resp *r,
                 int idle_seconds, int deadline_seconds, char *err, size_t errcap) {
    return request(net, "GET", url, headers, nheaders, NULL, 0, r, idle_seconds, deadline_seconds, err, errcap);
}
