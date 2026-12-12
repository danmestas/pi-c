/* HTTP/1.1 response parser tests. Every case is also fed byte by byte. */
#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "bearssl.h"
#include "http.h"
#include "net.h"

typedef struct {
    char body[1024];
    size_t len;
} sink;

static int collect(void *ctx, const char *bytes, size_t n) {
    sink *s = ctx;
    assert(s->len + n < sizeof s->body);
    memcpy(s->body + s->len, bytes, n);
    s->len += n;
    s->body[s->len] = '\0';
    return 0;
}

static int head_count(void *ctx, const pic_http_resp *r) {
    (void)r;
    ++*(int *)ctx;
    return 0;
}

/* want_rc: 0 complete, -1 malformed (during feed or at end). */
static void check(const char *in, size_t n, int want_rc, int want_status, const char *want_body, const char *want_err) {
    for (int bytewise = 0; bytewise < 2; bytewise++) {
        pic_http_resp r;
        sink s;
        int rc = 0;
        memset(&s, 0, sizeof s);
        pic_http_resp_init(&r, collect, &s);
        if (bytewise) {
            for (size_t i = 0; i < n && rc == 0; i++) {
                rc = pic_http_feed(&r, in + i, 1);
            }
        } else {
            rc = pic_http_feed(&r, in, n);
        }
        if (rc == 0) {
            rc = pic_http_end(&r);
        }
        if (rc != want_rc || (want_rc == 0 && (r.status != want_status || strcmp(s.body, want_body) != 0)) ||
            (want_err && !strstr(r.err, want_err))) {
            fprintf(stderr, "case %.50s (bytewise=%d): rc=%d status=%d body=[%s] err=[%s]\n", in, bytewise, rc, r.status,
                    s.body, r.err);
            assert(0);
        }
    }
}

#define OK(in, status, body) check(in, sizeof(in) - 1, 0, status, body, NULL)
#define BAD(in, err) check(in, sizeof(in) - 1, -1, 0, "", err)

typedef struct {
    unsigned char buf[16384];
    size_t len;
} pem_der;

static void pem_der_append(void *ctx, const void *src, size_t len) {
    pem_der *d = ctx;
    assert(len <= sizeof d->buf - d->len);
    memcpy(d->buf + d->len, src, len);
    d->len += len;
}

static void load_pem_object(const char *path, const char *want_name, pem_der *out) {
    FILE *f = fopen(path, "rb");
    unsigned char raw[32768];
    size_t n;
    br_pem_decoder_context pc;
    int got = 0;
    assert(f);
    n = fread(raw, 1, sizeof raw, f);
    fclose(f);
    assert(n > 0 && n < sizeof raw);
    out->len = 0;
    br_pem_decoder_init(&pc);
    for (size_t off = 0; off < n;) {
        size_t k = br_pem_decoder_push(&pc, raw + off, n - off);
        int ev = br_pem_decoder_event(&pc);
        off += k;
        if (ev == BR_PEM_BEGIN_OBJ) {
            if (!want_name || strcmp(br_pem_decoder_name(&pc), want_name) == 0) {
                out->len = 0;
                br_pem_decoder_setdest(&pc, pem_der_append, out);
            } else {
                br_pem_decoder_setdest(&pc, NULL, NULL);
            }
        } else if (ev == BR_PEM_END_OBJ) {
            if (out->len > 0) {
                got = 1;
                break;
            }
        } else if (ev == BR_PEM_ERROR) {
            assert(0);
        }
    }
    assert(got && out->len > 0);
}

static int srv_read(void *ctx, unsigned char *buf, size_t len) {
    int fd = *(int *)ctx;
    ssize_t r = read(fd, buf, len);
    return r > 0 ? (int)r : -1;
}

static int srv_write(void *ctx, const unsigned char *buf, size_t len) {
    int fd = *(int *)ctx;
    ssize_t r = write(fd, buf, len);
    return r > 0 ? (int)r : -1;
}

/* Starts a single-connection TLS 1.2 server using BearSSL on AF_INET (127.0.0.1) or AF_INET6 (::1).
 * Returns child pid (>0) and *port, or 0 if IPv6 loopback is unavailable on this host. */
static pid_t start_tls_server(int family, const char *cert_pem, const char *key_pem, int *port) {
    pem_der cert_der, key_der;
    br_skey_decoder_context sk;
    br_ec_private_key ec_sk;
    int l = socket(family, SOCK_STREAM, 0);
    int one = 1;
    pid_t kid;
    if (l < 0 && family == AF_INET6) {
        return 0;
    }
    assert(l >= 0);
    (void)setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (family == AF_INET) {
        struct sockaddr_in a;
        socklen_t alen = sizeof a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        assert(bind(l, (struct sockaddr *)&a, sizeof a) == 0 && listen(l, 1) == 0 &&
               getsockname(l, (struct sockaddr *)&a, &alen) == 0);
        *port = (int)ntohs(a.sin_port);
    } else {
        struct sockaddr_in6 a;
        socklen_t alen = sizeof a;
        memset(&a, 0, sizeof a);
        a.sin6_family = AF_INET6;
        a.sin6_addr = in6addr_loopback;
        if (bind(l, (struct sockaddr *)&a, sizeof a) != 0) {
            close(l);
            return 0;
        }
        assert(listen(l, 1) == 0 && getsockname(l, (struct sockaddr *)&a, &alen) == 0);
        *port = (int)ntohs(a.sin6_port);
    }
    load_pem_object(cert_pem, "CERTIFICATE", &cert_der);
    load_pem_object(key_pem, NULL, &key_der);
    br_skey_decoder_init(&sk);
    br_skey_decoder_push(&sk, key_der.buf, key_der.len);
    assert(br_skey_decoder_last_error(&sk) == 0 && br_skey_decoder_key_type(&sk) == BR_KEYTYPE_EC);
    ec_sk = *br_skey_decoder_get_ec(&sk);
    kid = fork();
    assert(kid >= 0);
    if (kid == 0) {
        int c = accept(l, NULL, NULL);
        close(l);
        if (c >= 0) {
            br_ssl_server_context sc;
            br_x509_certificate chain;
            unsigned char iobuf[BR_SSL_BUFSIZE_BIDI], seed[32];
            br_sslio_context io;
            memset(seed, 0x42, sizeof seed);
            chain.data = cert_der.buf;
            chain.data_len = cert_der.len;
            br_ssl_server_init_full_ec(&sc, &chain, 1, BR_KEYTYPE_SIGN, &ec_sk);
            br_ssl_engine_set_versions(&sc.eng, BR_TLS12, BR_TLS12);
            br_ssl_engine_set_buffer(&sc.eng, iobuf, sizeof iobuf, 1);
            br_ssl_engine_inject_entropy(&sc.eng, seed, sizeof seed);
            br_ssl_server_reset(&sc);
            br_sslio_init(&io, &sc.eng, srv_read, &c, srv_write, &c);
            if (br_sslio_write_all(&io, "ok", 2) == 0) {
                (void)br_sslio_flush(&io);
                (void)br_sslio_close(&io);
            }
            close(c);
        }
        _exit(0);
    }
    close(l);
    return kid;
}

static void make_cert(const char *dir, const char *name, const char *subj, const char *san) {
    char cnf[320], key[320], crt[320], cmd[1024];
    FILE *fp;
    int rc;
    (void)snprintf(cnf, sizeof cnf, "%s/%s.cnf", dir, name);
    (void)snprintf(key, sizeof key, "%s/%s.key", dir, name);
    (void)snprintf(crt, sizeof crt, "%s/%s.crt", dir, name);
    fp = fopen(cnf, "w");
    assert(fp != NULL);
    fprintf(fp, "[req]\ndistinguished_name = dn\nx509_extensions = v3\nprompt = no\n[dn]\nCN = test\n[v3]\n"
                "basicConstraints = critical,CA:TRUE\n");
    if (san) {
        fprintf(fp, "subjectAltName = %s\n", san);
    }
    assert(fclose(fp) == 0);
    /* ecparam + -config works on both macOS LibreSSL (/usr/bin/openssl) and OpenSSL 3. */
    (void)snprintf(cmd, sizeof cmd,
                   "openssl ecparam -name prime256v1 -genkey -noout -out '%s' >/dev/null 2>&1 && "
                   "openssl req -new -x509 -sha256 -key '%s' -days 2 -subj '%s' -config '%s' -extensions v3 "
                   "-out '%s' >/dev/null 2>&1",
                   key, key, subj, cnf, crt);
    rc = system(cmd);
    assert(rc == 0);
    /* Explicit non-group-writable modes so PIC_INPUT_TRUSTED accepts the cert under umask 0002. */
    assert(chmod(key, 0600) == 0);
    assert(chmod(crt, 0644) == 0);
}

static void test_ip_san_and_ca_pin(void) {
    char tmpl[] = "/tmp/pic-http-tls.XXXXXX";
    char *dir = mkdtemp(tmpl);
    char crt[256], key[256], other_crt[256], bad[256], err[256];
    int port = 0, status = 0;
    pid_t kid;
    pic_net *n;
    assert(dir);
    make_cert(dir, "ip4_ok", "/CN=test", "IP:127.0.0.1");
    make_cert(dir, "ip4_wrong", "/CN=test", "IP:10.0.0.1");
    make_cert(dir, "dns_only", "/CN=localhost", "DNS:localhost");
    make_cert(dir, "cn_only", "/CN=127.0.0.1", NULL);
    make_cert(dir, "ip6_ok", "/CN=test", "IP:::1");

    /* 1. IPv4 literal 127.0.0.1 against cert with IP:127.0.0.1 SAN -> PASS */
    (void)snprintf(crt, sizeof crt, "%s/ip4_ok.crt", dir);
    (void)snprintf(key, sizeof key, "%s/ip4_ok.key", dir);
    kid = start_tls_server(AF_INET, crt, key, &port);
    assert(kid > 0);
    n = pic_net_new_ca(crt, err, sizeof err);
    assert(n);
    if (pic_net_connect(n, "127.0.0.1", port, 1, 5, 5) != 0) {
        fprintf(stderr, "ip4_ok failed: %s\n", pic_net_error(n));
        assert(0);
    }
    {
        char got[8] = "";
        long r = pic_net_read(n, got, sizeof got - 1);
        assert(r == 2 && strcmp(got, "ok") == 0);
    }
    pic_net_free(n);
    (void)waitpid(kid, &status, 0);

    /* 1b. Real DER buffer check + every prefix truncation fails closed */
    {
        pem_der d;
        unsigned char ip_ok[4] = {127, 0, 0, 1}, ip_bad[4] = {10, 0, 0, 1};
        load_pem_object(crt, "CERTIFICATE", &d);
        assert(pic_net_cert_matches_ip(d.buf, d.len, ip_ok, 4) == 1);
        assert(pic_net_cert_matches_ip(d.buf, d.len, ip_bad, 4) == 0);
        for (size_t k = 0; k < d.len; k++) {
            assert(pic_net_cert_matches_ip(d.buf, k, ip_ok, 4) == 0);
        }
    }

    /* 2. IPv4 literal 127.0.0.1 against cert with IP:10.0.0.1 SAN -> FAIL (another host name) */
    (void)snprintf(crt, sizeof crt, "%s/ip4_wrong.crt", dir);
    (void)snprintf(key, sizeof key, "%s/ip4_wrong.key", dir);
    kid = start_tls_server(AF_INET, crt, key, &port);
    assert(kid > 0);
    n = pic_net_new_ca(crt, err, sizeof err);
    assert(n);
    assert(pic_net_connect(n, "127.0.0.1", port, 1, 5, 5) == -1);
    assert(pic_net_tls_failed(n) && strstr(pic_net_error(n), "another host name"));
    pic_net_free(n);
    (void)waitpid(kid, &status, 0);

    /* 3. IPv4 literal 127.0.0.1 against cert with ONLY DNS:localhost SAN -> FAIL */
    (void)snprintf(crt, sizeof crt, "%s/dns_only.crt", dir);
    (void)snprintf(key, sizeof key, "%s/dns_only.key", dir);
    kid = start_tls_server(AF_INET, crt, key, &port);
    assert(kid > 0);
    n = pic_net_new_ca(crt, err, sizeof err);
    assert(n);
    assert(pic_net_connect(n, "127.0.0.1", port, 1, 5, 5) == -1);
    assert(pic_net_tls_failed(n) && strstr(pic_net_error(n), "another host name"));
    pic_net_free(n);
    (void)waitpid(kid, &status, 0);

    /* 3b. DNS host localhost against DNS:localhost cert still passes through br_x509_minimal */
    kid = start_tls_server(AF_INET, crt, key, &port);
    assert(kid > 0);
    n = pic_net_new_ca(crt, err, sizeof err);
    assert(n);
    if (pic_net_connect(n, "localhost", port, 1, 5, 5) != 0) {
        fprintf(stderr, "dns_only localhost failed: %s\n", pic_net_error(n));
        assert(0);
    }
    pic_net_free(n);
    (void)waitpid(kid, &status, 0);

    /* 4. IPv4 literal 127.0.0.1 against cert with ONLY CN=127.0.0.1 (no SAN) -> FAIL */
    (void)snprintf(crt, sizeof crt, "%s/cn_only.crt", dir);
    (void)snprintf(key, sizeof key, "%s/cn_only.key", dir);
    kid = start_tls_server(AF_INET, crt, key, &port);
    assert(kid > 0);
    n = pic_net_new_ca(crt, err, sizeof err);
    assert(n);
    assert(pic_net_connect(n, "127.0.0.1", port, 1, 5, 5) == -1);
    assert(pic_net_tls_failed(n) && strstr(pic_net_error(n), "another host name"));
    pic_net_free(n);
    (void)waitpid(kid, &status, 0);

    /* 5. IPv6 literal ::1 against cert with IP:::1 SAN -> PASS */
    (void)snprintf(crt, sizeof crt, "%s/ip6_ok.crt", dir);
    (void)snprintf(key, sizeof key, "%s/ip6_ok.key", dir);
    kid = start_tls_server(AF_INET6, crt, key, &port);
    if (kid > 0) {
        char got[8] = "";
        n = pic_net_new_ca(crt, err, sizeof err);
        assert(n);
        if (pic_net_connect(n, "::1", port, 1, 5, 5) != 0) {
            fprintf(stderr, "ip6_ok failed: %s\n", pic_net_error(n));
            assert(0);
        }
        assert(pic_net_read(n, got, sizeof got - 1) == 2 && strcmp(got, "ok") == 0);
        pic_net_free(n);
        (void)waitpid(kid, &status, 0);
    }

    /* 6. Strict CA pin rejects a server signed by another CA */
    (void)snprintf(crt, sizeof crt, "%s/ip4_ok.crt", dir);
    (void)snprintf(key, sizeof key, "%s/ip4_ok.key", dir);
    (void)snprintf(other_crt, sizeof other_crt, "%s/ip4_wrong.crt", dir);
    kid = start_tls_server(AF_INET, crt, key, &port);
    assert(kid > 0);
    n = pic_net_new_ca(other_crt, err, sizeof err);
    assert(n);
    assert(pic_net_connect(n, "127.0.0.1", port, 1, 5, 5) == -1);
    assert(pic_net_tls_failed(n) && strstr(pic_net_error(n), "not signed by a trusted CA"));
    pic_net_free(n);
    (void)waitpid(kid, &status, 0);

    /* 7. pic_net_new_ca fails cleanly on missing or non-PEM file without fallback */
    (void)snprintf(bad, sizeof bad, "%s/missing.pem", dir);
    assert(!pic_net_new_ca(bad, err, sizeof err) && strstr(err, "cannot read"));
    {
        FILE *f;
        (void)snprintf(bad, sizeof bad, "%s/notpem.pem", dir);
        f = fopen(bad, "wb");
        assert(f);
        fputs("not a certificate\n", f);
        fclose(f);
        assert(chmod(bad, 0644) == 0);
        assert(!pic_net_new_ca(bad, err, sizeof err) && strstr(err, "holds no certificate"));
    }

    {
        char rm[512];
        (void)snprintf(rm, sizeof rm, "rm -rf '%s'", dir);
        assert(system(rm) == 0);
    }
}

int main(void) {
    /* Chunked, with extensions, mixed-case hex and trailers. */
    OK("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Type: text/event-stream\r\n\r\n"
       "5\r\nhello\r\nA;ext=1\r\n, world!!!\r\n0\r\nX-Trailer: y\r\n\r\n",
       200, "hello, world!!!");
    /* Content-Length, bare-LF lines, an interim 100 response first. */
    OK("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 401 Unauthorized\ncontent-length: 4\n\nnope", 401, "nope");
    /* Body until the connection ends. */
    OK("HTTP/1.0 200 OK\r\n\r\nall of it", 200, "all of it");
    /* No body for 204; duplicate equal lengths are fine. */
    OK("HTTP/1.1 204 No Content\r\n\r\n", 204, "");
    OK("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nContent-Length: 2\r\n\r\nok", 200, "ok");
    /* Headers captured. */
    {
        const char in[] = "HTTP/1.1 429 Too Many\r\nRetry-After:  7 \r\nrequest-id: req_1\r\nContent-Length: 0\r\n\r\n";
        pic_http_resp r;
        pic_http_resp_init(&r, NULL, NULL);
        assert(pic_http_feed(&r, in, sizeof in - 1) == 0 && pic_http_done(&r));
        assert(r.status == 429 && strcmp(r.retry_after, "7") == 0 && strcmp(r.request_id, "req_1") == 0);
        assert(r.ratelimit[0] == '\0');
    }
    /* Rate-limit headers, Anthropic's and the x-ratelimit family, kept as lines. */
    {
        const char in[] = "HTTP/1.1 429 Too Many\r\nAnthropic-RateLimit-Tokens-Reset: 2026-11-22T15:45:00Z\r\n"
                          "x-ratelimit-remaining-requests:  0 \r\nx-other: 1\r\nContent-Length: 0\r\n\r\n";
        pic_http_resp r;
        pic_http_resp_init(&r, NULL, NULL);
        assert(pic_http_feed(&r, in, sizeof in - 1) == 0 && pic_http_done(&r));
        assert(strcmp(r.ratelimit, "anthropic-ratelimit-tokens-reset: 2026-11-22T15:45:00Z\n"
                                   "x-ratelimit-remaining-requests: 0\n") == 0);
    }
    { /* remote control's relay: whether the lane's reader is connected */
        const char in[] = "HTTP/1.1 204 No Content\r\npic-peer: 1\r\n\r\n";
        pic_http_resp r;
        pic_http_resp_init(&r, NULL, NULL);
        assert(pic_http_feed(&r, in, sizeof in - 1) == 0 && pic_http_done(&r));
        assert(r.status == 204 && strcmp(r.peer, "1") == 0);
    }
    { /* on_head: once, at the final response's headers, before any body byte (a quiet stream is up) */
        const char in[] = "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n\r\n";
        pic_http_resp r;
        sink s;
        int heads = 0;
        memset(&s, 0, sizeof s);
        pic_http_resp_init(&r, collect, &s);
        r.on_head = head_count;
        r.ctx = &heads;
        assert(pic_http_feed(&r, in, sizeof in - 1) == 0);
        assert(heads == 1 && r.status == 200 && !r.body_started);
    }

    /* Smuggling and corruption guards. */
    BAD("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Length: 3\r\n\r\n", "both chunked");
    BAD("HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, chunked\r\n\r\n", "transfer encoding");
    BAD("HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\n\r\n", "compressed");
    BAD("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nContent-Length: 3\r\n\r\n", "conflicting");
    BAD("HTTP/1.1 200 OK\r\nContent-Length: 1x\r\n\r\n", "content length");
    BAD("HTTP/1.1 200 OK\r\nX: a\r\n folded\r\n\r\n", "folded");
    BAD("HTTP/1.1 200 OK\r\nBad Name: a\r\n\r\n", "header name");
    BAD("HTTP/2 200\r\n\r\n", "status line");
    BAD("HTTP/1.1 20 OK\r\n\r\n", "status line");
    BAD("HTTP/1.1 101 Switching\r\n\r\n", "protocol switch");
    /* Chunk framing. */
    BAD("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nz\r\n", "chunk size");
    BAD("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nabc\r\n", "longer than its size");
    BAD("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nFFFFFFFFFFFFFFFFF\r\n", "overflows");
    /* Truncation at every kind of boundary is an error at the end. */
    BAD("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhel", "ended before");
    BAD("HTTP/1.1 200 OK\r\nContent-Length: 9\r\n\r\nshort", "ended before");
    BAD("HTTP/1.1 200 OK\r\nContent-Le", "ended before");
    /* Nothing may follow a complete response. */
    BAD("HTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\nab", "after the end");
    /* Header size cap. */
    {
        static char big[70000];
        size_t n;
        memcpy(big, "HTTP/1.1 200 OK\r\n", 17);
        n = 17;
        while (n + 20 < sizeof big - 4) {
            memcpy(big + n, "X-Pad: aaaaaaaaaaa\r\n", 20);
            n += 20;
        }
        check(big, n, -1, 0, "", "exceed");
    }
    /* The built-in roots load: PIC_CA=builtin skips the system bundles, and a
     * TLS connection then fails at the network (nothing listens on port 9),
     * not at the certificates. */
    {
        char err[256];
        pic_net *n;
        (void)setenv("PIC_CA", "builtin", 1);
        n = pic_net_new(err, sizeof err);
        if (!n || pic_net_connect(n, "127.0.0.1", 9, 1, 2, 2) == 0 || strstr(pic_net_error(n), "certificate") ||
            strstr(pic_net_error(n), "bundle")) {
            fprintf(stderr, "builtin roots: %s\n", n ? pic_net_error(n) : err);
            return 1;
        }
        pic_net_free(n);
        (void)unsetenv("PIC_CA");
    }
    /* A TLS failure at the network names the step once, then the cause whole: the cause is
     * copied out before the message is written over it. */
    {
        char err[256];
        pic_net *n;
        struct sockaddr_in a;
        socklen_t alen = sizeof a;
        int l = socket(AF_INET, SOCK_STREAM, 0), status = 0;
        pid_t kid;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        assert(l >= 0 && bind(l, (struct sockaddr *)&a, sizeof a) == 0 && listen(l, 1) == 0 &&
               getsockname(l, (struct sockaddr *)&a, &alen) == 0);
        kid = fork();
        assert(kid >= 0);
        if (kid == 0) { /* takes the connection and closes it before any TLS */
            int c = accept(l, NULL, NULL);
            char b[64];
            if (c >= 0) {
                if (read(c, b, sizeof b) < 0)
                    _exit(1);
                close(c);
            }
            _exit(0);
        }
        close(l);
        n = pic_net_new(err, sizeof err);
        assert(n && pic_net_connect(n, "127.0.0.1", ntohs(a.sin_port), 1, 5, 5) == -1);
        if (strcmp(pic_net_error(n), "the TLS handshake: the server closed the connection") != 0 &&
            strcmp(pic_net_error(n), "the TLS handshake: recv: Connection reset by peer") != 0) {
            fprintf(stderr, "tls failure: \"%s\"\n", pic_net_error(n));
            return 1;
        }
        pic_net_free(n);
        (void)waitpid(kid, &status, 0);
    }
    test_ip_san_and_ca_pin();
    puts("http: all cases pass, whole and byte by byte");
    return 0;
}
