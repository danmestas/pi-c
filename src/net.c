/* Outgoing connections over TCP and BearSSL, adapted from suit's tls.c and
 * anchors.c. TLS 1.2 only, ECDHE key exchange, AEAD ciphers only. BearSSL is
 * built to make no system call: this file gives it entropy and the date. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "bearssl.h"
#include "net.h"
#include "input.h"
#include "platform.h"

#include "ca_bundle.inc"

#define ANCHORS_FILE_MAX (1u << 20) /* bytes of PEM */
#define ANCHORS_MAX 512             /* certificates kept */
#define ANCHORS_DER_MAX 16384       /* bytes of one certificate */
#define LEAF_DER_MAX 65536u         /* bytes of the peer's leaf certificate */
#define ADDRS_MAX 16

#ifdef MSG_NOSIGNAL
#define SEND_FLAGS MSG_NOSIGNAL
#else
#define SEND_FLAGS 0
#endif

/* One address from the name lookup, as the lookup's child sends it. The first
 * record's err is getaddrinfo's result. */
typedef struct {
    int32_t err, family, socktype, protocol;
    uint32_t len;
    struct sockaddr_storage addr;
} addr_rec;

/* Wraps br_x509_minimal to enforce RFC 6125/9525 iPAddress SAN matching when the
 * target host is a literal IPv4 or IPv6 address (br_x509_minimal matches dNSName only). */
typedef struct {
    const br_x509_class *vtable;
    br_x509_minimal_context *inner;
    unsigned char ip[16];
    size_t ip_len; /* 0: DNS host; 4: IPv4; 16: IPv6 */
    unsigned cert_index;
    unsigned char *leaf;
    size_t leaf_len, leaf_cap;
    int leaf_over;
    int ip_matched;
} net_x509_ip_ctx;

struct pic_net {
    br_ssl_client_context cc;
    br_x509_minimal_context xc;
    net_x509_ip_ctx xw;
    br_sslio_context io;
    unsigned char iobuf[BR_SSL_BUFSIZE_BIDI];
    size_t anchors_n;
    br_x509_trust_anchor ta[ANCHORS_MAX];
    size_t arena_used;
    unsigned char *arena; /* anchors' names and keys; fits in the PEM's size */
    int fd, tls, eof, failed_tls, idle_ms;
    int web, web_port, refused;
    int stop_fd; /* readable: every wait ends at once (pic_net_stop_fd), or -1 */
    uint64_t deadline; /* CLOCK_MONOTONIC ns */
    uint64_t limit; /* absolute caller's deadline, including across reconnects; 0: none */
    /* The last connect's steps, CLOCK_MONOTONIC ns: its start, the name looked up, the socket
     * connected, the TLS handshake done (0: not reached); pic_net_phases reads them. */
    uint64_t t_start, t_dns, t_tcp, t_tls;
    char err[300];
};

static int why(pic_net *n, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(n->err, sizeof n->err, fmt, ap);
    va_end(ap);
    return -1;
}

static uint64_t now_ns(void) { return pic_platform_get()->mono_ns(); }

_Atomic sig_atomic_t pic_interrupted;
int pic_side_fd = -1;
void (*pic_side_ready)(void);

int pic_watch_fd = -1;
void (*pic_watch_ready)(void);

int pic_push_fd = -1;
void (*pic_push_ready)(void);

#define PIC_INTR_WATCHERS_MAX 16
static pthread_mutex_t pic_intr_mu = PTHREAD_MUTEX_INITIALIZER;
static int pic_intr_pipe[2] = {-1, -1};
static _Atomic int pic_intr_wfd = -1;
static _Atomic int pic_intr_watchers[PIC_INTR_WATCHERS_MAX] = {
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};

int pic_interrupt_fd(void) {
    pthread_mutex_lock(&pic_intr_mu);
    if (pic_intr_pipe[0] < 0) {
        if (pipe(pic_intr_pipe) == 0) {
            for (int i = 0; i < 2; i++) {
                int fl = fcntl(pic_intr_pipe[i], F_GETFL, 0);
                (void)fcntl(pic_intr_pipe[i], F_SETFD, FD_CLOEXEC);
                if (fl >= 0) {
                    (void)fcntl(pic_intr_pipe[i], F_SETFL, fl | O_NONBLOCK);
                }
            }
            atomic_store(&pic_intr_wfd, pic_intr_pipe[1]);
            if (pic_interrupted) {
                char b = 'i';
                (void)!write(pic_intr_pipe[1], &b, 1);
            }
        } else {
            pic_intr_pipe[0] = pic_intr_pipe[1] = -1;
        }
    }
    int rfd = pic_intr_pipe[0];
    pthread_mutex_unlock(&pic_intr_mu);
    return rfd;
}

static pthread_mutex_t pic_main_tid_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_t pic_main_tid;
static int pic_main_tid_set;

void pic_main_thread_mark(void) {
    pthread_mutex_lock(&pic_main_tid_mu);
    pic_main_tid = pthread_self();
    pic_main_tid_set = 1;
    pthread_mutex_unlock(&pic_main_tid_mu);
}

void pic_main_thread_ensure(void) {
    pthread_mutex_lock(&pic_main_tid_mu);
    if (!pic_main_tid_set) {
        pic_main_tid = pthread_self();
        pic_main_tid_set = 1;
    }
    pthread_mutex_unlock(&pic_main_tid_mu);
}

int pic_is_main_thread(void) {
    int ok;
    pthread_mutex_lock(&pic_main_tid_mu);
    ok = !pic_main_tid_set || pthread_equal(pthread_self(), pic_main_tid);
    pthread_mutex_unlock(&pic_main_tid_mu);
    return ok;
}

void pic_interrupt_notify(void) {
    int saved_errno = errno;
    char b = 'i';
    int wfd = atomic_load(&pic_intr_wfd);
    if (wfd >= 0) {
        (void)!write(wfd, &b, 1);
    }
    for (int i = 0; i < PIC_INTR_WATCHERS_MAX; i++) {
        int fd = atomic_load(&pic_intr_watchers[i]);
        if (fd >= 0) {
            (void)!write(fd, &b, 1);
        }
    }
    errno = saved_errno;
}

void pic_interrupt_reset(void) {
    pic_interrupted = 0;
    pthread_mutex_lock(&pic_intr_mu);
    if (pic_intr_pipe[0] >= 0) {
        char buf[64];
        while (read(pic_intr_pipe[0], buf, sizeof buf) > 0) {
        }
    }
    pthread_mutex_unlock(&pic_intr_mu);
    if (pic_interrupted) {
        pic_interrupt_notify();
    }
}

void pic_interrupt_drain_if_clear(void) {
    if (pic_interrupted) {
        return;
    }
    pthread_mutex_lock(&pic_intr_mu);
    if (!pic_interrupted && pic_intr_pipe[0] >= 0) {
        char buf[64];
        while (read(pic_intr_pipe[0], buf, sizeof buf) > 0) {
        }
    }
    pthread_mutex_unlock(&pic_intr_mu);
    if (pic_interrupted) {
        pic_interrupt_notify();
    }
}

void pic_interrupt_watch(int wfd) {
    if (wfd < 0) {
        return;
    }
    pthread_mutex_lock(&pic_intr_mu);
    for (int i = 0; i < PIC_INTR_WATCHERS_MAX; i++) {
        if (atomic_load(&pic_intr_watchers[i]) == wfd) {
            pthread_mutex_unlock(&pic_intr_mu);
            return;
        }
    }
    for (int i = 0; i < PIC_INTR_WATCHERS_MAX; i++) {
        if (atomic_load(&pic_intr_watchers[i]) < 0) {
            atomic_store(&pic_intr_watchers[i], wfd);
            break;
        }
    }
    pthread_mutex_unlock(&pic_intr_mu);
}

int pic_side_any(void) {
    if (!pic_is_main_thread()) {
        return 0;
    }
    return (pic_side_fd >= 0 && pic_side_ready) || (pic_watch_fd >= 0 && pic_watch_ready) ||
           (pic_push_fd >= 0 && pic_push_ready);
}

void pic_side_poll(int ms) {
    if (!pic_is_main_thread()) {
        return;
    }
    struct pollfd p[3] = {{pic_side_ready ? pic_side_fd : -1, POLLIN, 0},
                          {pic_watch_ready ? pic_watch_fd : -1, POLLIN, 0},
                          {pic_push_ready ? pic_push_fd : -1, POLLIN, 0}};
    if (!pic_side_any() || poll(p, 3, ms) <= 0) {
        return;
    }
    if (p[0].revents && pic_side_ready) {
        pic_side_ready();
    }
    if (p[1].revents && pic_watch_ready) {
        pic_watch_ready();
    }
    if (p[2].revents && pic_push_ready) {
        pic_push_ready();
    }
}

/* Waits until fd is ready for ev, within the idle limit and the deadline;
 * the side, watch, and push descriptors are served meanwhile without counting as progress. */
static int wait_fd(pic_net *n, int fd, short ev, const char *what) {
    uint64_t idle_end = now_ns() + (uint64_t)n->idle_ms * 1000000u;
    int on_main = pic_is_main_thread();
    for (;;) {
        uint64_t now = now_ns(), left, idle_left;
        int ms, r;
        struct pollfd p[5];
        if (pic_interrupted) {
            return why(n, "%s: interrupted", what);
        }
        if (now >= n->deadline) {
            return why(n, "%s: the request ran past its deadline", what);
        }
        if (now >= idle_end) {
            return why(n, "%s sent nothing for %d seconds", what, n->idle_ms / 1000);
        }
        left = (n->deadline - now) / 1000000u + 1;
        idle_left = (idle_end - now) / 1000000u + 1;
        ms = (int)(left < idle_left ? left : idle_left);
        p[0].fd = fd;
        p[0].events = ev;
        p[0].revents = 0;
        p[1].fd = on_main && pic_side_ready ? pic_side_fd : -1;
        p[1].events = POLLIN;
        p[1].revents = 0;
        p[2].fd = on_main && pic_watch_ready ? pic_watch_fd : -1;
        p[2].events = POLLIN;
        p[2].revents = 0;
        p[3].fd = n->stop_fd;
        p[3].events = POLLIN;
        p[3].revents = 0;
        p[4].fd = on_main && pic_push_ready ? pic_push_fd : -1;
        p[4].events = POLLIN;
        p[4].revents = 0;
        r = poll(p, 5, ms);
        if (r > 0 && p[3].revents) {
            return why(n, "%s: stopped", what);
        }
        if (r > 0 && on_main && p[1].revents && pic_side_ready) {
            pic_side_ready();
        }
        if (r > 0 && on_main && p[2].revents && pic_watch_ready) {
            pic_watch_ready();
        }
        if (r > 0 && on_main && p[4].revents && pic_push_ready) {
            pic_push_ready();
        }
        if (r > 0 && p[0].revents) {
            return 0;
        }
        if (r < 0 && errno != EINTR) {
            return why(n, "poll: %s", strerror(errno));
        }
    }
}

/* ---- trust anchors ---------------------------------------------------------- */

static const char *const system_bundles[] = {
    "/etc/ssl/cert.pem",                  /* macOS, Alpine, the BSDs */
    "/etc/ssl/certs/ca-certificates.crt", /* Debian, Ubuntu, Arch */
    "/etc/pki/tls/certs/ca-bundle.crt",   /* Fedora, RHEL */
    "/etc/ssl/ca-bundle.pem",             /* openSUSE */
};

typedef struct {
    unsigned char der[ANCHORS_DER_MAX];
    size_t len;
    int over;
} der_buf;

static void der_append(void *ctx, const void *src, size_t len) {
    der_buf *d = ctx;
    d->over = d->over || len > ANCHORS_DER_MAX - d->len;
    if (!d->over) {
        memcpy(d->der + d->len, src, len);
        d->len += len;
    }
}

static unsigned char *net_keep(pic_net *n, const void *src, size_t len) {
    unsigned char *p = n->arena + n->arena_used; /* fits: see struct pic_net */
    memcpy(p, src, len);
    n->arena_used += len;
    return p;
}

static void dn_append(void *ctx, const void *src, size_t len) { (void)net_keep(ctx, src, len); }

/* Adds the certificate in d as a trust anchor; one BearSSL cannot use (an
 * unsupported key type) is passed over. */
static void add_cert(pic_net *n, const der_buf *d) {
    br_x509_decoder_context dc;
    const br_x509_pkey *pk;
    br_x509_trust_anchor *ta;
    size_t mark = n->arena_used;
    if (d->over || n->anchors_n == ANCHORS_MAX) {
        return;
    }
    br_x509_decoder_init(&dc, dn_append, n);
    br_x509_decoder_push(&dc, d->der, d->len);
    pk = br_x509_decoder_get_pkey(&dc);
    if (!pk) {
        n->arena_used = mark;
        return;
    }
    ta = &n->ta[n->anchors_n++];
    ta->dn.data = n->arena + mark;
    ta->dn.len = n->arena_used - mark;
    ta->flags = br_x509_decoder_isCA(&dc) ? BR_X509_TA_CA : 0;
    ta->pkey.key_type = pk->key_type;
    if (pk->key_type == BR_KEYTYPE_RSA) {
        ta->pkey.key.rsa.n = net_keep(n, pk->key.rsa.n, pk->key.rsa.nlen);
        ta->pkey.key.rsa.nlen = pk->key.rsa.nlen;
        ta->pkey.key.rsa.e = net_keep(n, pk->key.rsa.e, pk->key.rsa.elen);
        ta->pkey.key.rsa.elen = pk->key.rsa.elen;
    } else {
        ta->pkey.key.ec.curve = pk->key.ec.curve;
        ta->pkey.key.ec.q = net_keep(n, pk->key.ec.q, pk->key.ec.qlen);
        ta->pkey.key.ec.qlen = pk->key.ec.qlen;
    }
}

static int parse_pem(pic_net *n, const unsigned char *data, size_t len, const char *path) {
    br_pem_decoder_context pc;
    der_buf *d = calloc(1, sizeof *d);
    int in = 0, cert = 0, newline = 1, ok = 1;
    if (!d) {
        return why(n, "out of memory");
    }
    br_pem_decoder_init(&pc);
    while (ok && len > 0) {
        size_t k = br_pem_decoder_push(&pc, data, len);
        int ev;
        data += k;
        len -= k;
        ev = br_pem_decoder_event(&pc);
        if (ev == BR_PEM_BEGIN_OBJ) {
            in = 1;
            d->len = 0;
            d->over = 0;
            cert = strcmp(br_pem_decoder_name(&pc), "CERTIFICATE") == 0;
            br_pem_decoder_setdest(&pc, der_append, d);
        } else if (ev == BR_PEM_END_OBJ) {
            in = 0;
            if (cert) {
                add_cert(n, d);
            }
        } else if (ev == BR_PEM_ERROR) {
            ok = 0;
        }
        if (len == 0 && newline) { /* a last line without its newline */
            newline = 0;
            data = (const unsigned char *)"\n";
            len = 1;
        }
    }
    free(d);
    if (!ok || in) {
        return why(n, "%s is not PEM text", path);
    }
    return n->anchors_n > 0 ? 0 : why(n, "%s holds no certificate pic can use", path);
}

/* ---- leaf certificate iPAddress SAN check (RFC 6125 / RFC 9525) ------------ */

/* Reads one strict DER TLV from [*p, end): tag, value slice and length; advances *p.
 * Rejects high-tag-number form, indefinite lengths, non-minimal lengths and truncation. */
static int net_der_next(const unsigned char **p, const unsigned char *end, unsigned char *tag, const unsigned char **val,
                        size_t *vlen) {
    unsigned char t, lb;
    size_t len = 0;
    if (*p >= end) {
        return -1;
    }
    t = *(*p)++;
    if ((t & 0x1Fu) == 0x1Fu || *p >= end) {
        return -1;
    }
    lb = *(*p)++;
    if ((lb & 0x80u) == 0) {
        len = lb;
    } else {
        unsigned nb = lb & 0x7Fu;
        if (nb == 0 || nb > 4 || (size_t)(end - *p) < nb || (*p)[0] == 0) {
            return -1;
        }
        for (unsigned i = 0; i < nb; i++) {
            len = (len << 8) | *(*p)++;
        }
        if (len < 128u) {
            return -1;
        }
    }
    if (len > (size_t)(end - *p)) {
        return -1;
    }
    *tag = t;
    *val = *p;
    *vlen = len;
    *p += len;
    return 0;
}

int pic_net_cert_matches_ip(const unsigned char *der, size_t len, const unsigned char *ip, size_t ip_len) {
    static const unsigned char oid_san[3] = {0x55, 0x1d, 0x11}; /* 2.5.29.17 */
    static const unsigned char tbs_tags[6] = {0x02, 0x30, 0x30, 0x30, 0x30, 0x30};
    const unsigned char *p, *end, *cert_v, *tbs_v, *ext_wrap_v = NULL, *exts_v;
    size_t cert_n, tbs_n, ext_wrap_n = 0, exts_n;
    unsigned char tag;
    int seen_uid1 = 0, seen_uid2 = 0, san_count = 0, matched = 0;
    if (!der || len == 0 || !ip || (ip_len != 4 && ip_len != 16)) {
        return 0;
    }
    p = der;
    end = der + len;
    if (net_der_next(&p, end, &tag, &cert_v, &cert_n) != 0 || tag != 0x30 || p != end) {
        return 0;
    }
    p = cert_v;
    end = cert_v + cert_n;
    if (net_der_next(&p, end, &tag, &tbs_v, &tbs_n) != 0 || tag != 0x30) {
        return 0;
    }
    p = tbs_v;
    end = tbs_v + tbs_n;
    /* Only X.509 v3 certificates carry extensions: [0] EXPLICIT INTEGER 2. */
    {
        const unsigned char *ver_v;
        size_t ver_n;
        if (net_der_next(&p, end, &tag, &ver_v, &ver_n) != 0 || tag != 0xA0 || ver_n != 3 || ver_v[0] != 0x02 ||
            ver_v[1] != 0x01 || ver_v[2] != 0x02) {
            return 0;
        }
    }
    for (size_t i = 0; i < sizeof tbs_tags; i++) {
        const unsigned char *skip_v;
        size_t skip_n;
        if (net_der_next(&p, end, &tag, &skip_v, &skip_n) != 0 || tag != tbs_tags[i]) {
            return 0;
        }
    }
    while (p < end) {
        const unsigned char *opt_v;
        size_t opt_n;
        if (net_der_next(&p, end, &tag, &opt_v, &opt_n) != 0) {
            return 0;
        }
        if (tag == 0x81 && !seen_uid1 && !seen_uid2 && !ext_wrap_v) {
            seen_uid1 = 1;
        } else if (tag == 0x82 && !seen_uid2 && !ext_wrap_v) {
            seen_uid2 = 1;
        } else if (tag == 0xA3 && !ext_wrap_v) {
            ext_wrap_v = opt_v;
            ext_wrap_n = opt_n;
        } else {
            return 0;
        }
    }
    if (!ext_wrap_v) {
        return 0;
    }
    p = ext_wrap_v;
    end = ext_wrap_v + ext_wrap_n;
    if (net_der_next(&p, end, &tag, &exts_v, &exts_n) != 0 || tag != 0x30 || p != end) {
        return 0;
    }
    p = exts_v;
    end = exts_v + exts_n;
    while (p < end) {
        const unsigned char *ext_v, *ep, *eend, *oid_v, *val_v;
        size_t ext_n, oid_n, val_n;
        if (net_der_next(&p, end, &tag, &ext_v, &ext_n) != 0 || tag != 0x30) {
            return 0;
        }
        ep = ext_v;
        eend = ext_v + ext_n;
        if (net_der_next(&ep, eend, &tag, &oid_v, &oid_n) != 0 || tag != 0x06) {
            return 0;
        }
        if (net_der_next(&ep, eend, &tag, &val_v, &val_n) != 0) {
            return 0;
        }
        if (tag == 0x01) { /* optional critical BOOLEAN */
            if (val_n != 1 || (val_v[0] != 0x00 && val_v[0] != 0xFF)) {
                return 0;
            }
            if (net_der_next(&ep, eend, &tag, &val_v, &val_n) != 0) {
                return 0;
            }
        }
        if (tag != 0x04 || ep != eend) {
            return 0;
        }
        if (oid_n == sizeof oid_san && memcmp(oid_v, oid_san, sizeof oid_san) == 0) {
            const unsigned char *sp = val_v, *send = val_v + val_n, *gns_v, *gp, *gend;
            size_t gns_n;
            if (++san_count > 1) {
                return 0;
            }
            if (net_der_next(&sp, send, &tag, &gns_v, &gns_n) != 0 || tag != 0x30 || sp != send) {
                return 0;
            }
            gp = gns_v;
            gend = gns_v + gns_n;
            while (gp < gend) {
                const unsigned char *gn_v;
                size_t gn_n;
                if (net_der_next(&gp, gend, &tag, &gn_v, &gn_n) != 0) {
                    return 0;
                }
                if (tag == 0x87 && gn_n == ip_len && memcmp(gn_v, ip, ip_len) == 0) {
                    matched = 1;
                }
            }
        }
    }
    return san_count == 1 && matched ? 1 : 0;
}

static void net_x509_start_chain(const br_x509_class **ctx, const char *server_name) {
    net_x509_ip_ctx *w = (net_x509_ip_ctx *)(void *)ctx;
    w->cert_index = 0;
    w->leaf_len = 0;
    w->leaf_over = 0;
    w->ip_matched = 0;
    w->inner->vtable->start_chain(&w->inner->vtable, w->ip_len ? NULL : server_name);
}

static void net_x509_start_cert(const br_x509_class **ctx, uint32_t length) {
    net_x509_ip_ctx *w = (net_x509_ip_ctx *)(void *)ctx;
    if (w->ip_len > 0 && w->cert_index == 0) {
        w->leaf_len = 0;
        w->leaf_over = 0;
        if (length == 0 || length > LEAF_DER_MAX) {
            w->leaf_over = 1;
        } else if (length > w->leaf_cap) {
            unsigned char *grown = realloc(w->leaf, length);
            if (!grown) {
                w->leaf_over = 1;
            } else {
                w->leaf = grown;
                w->leaf_cap = length;
            }
        }
    }
    w->inner->vtable->start_cert(&w->inner->vtable, length);
}

static void net_x509_append(const br_x509_class **ctx, const unsigned char *buf, size_t len) {
    net_x509_ip_ctx *w = (net_x509_ip_ctx *)(void *)ctx;
    if (w->ip_len > 0 && w->cert_index == 0 && !w->leaf_over) {
        if (!w->leaf || len > w->leaf_cap - w->leaf_len) {
            w->leaf_over = 1;
        } else {
            memcpy(w->leaf + w->leaf_len, buf, len);
            w->leaf_len += len;
        }
    }
    w->inner->vtable->append(&w->inner->vtable, buf, len);
}

static void net_x509_end_cert(const br_x509_class **ctx) {
    net_x509_ip_ctx *w = (net_x509_ip_ctx *)(void *)ctx;
    if (w->ip_len > 0 && w->cert_index == 0) {
        if (!w->leaf_over && w->leaf && w->leaf_len > 0) {
            w->ip_matched = pic_net_cert_matches_ip(w->leaf, w->leaf_len, w->ip, w->ip_len);
        }
    }
    w->cert_index++;
    w->inner->vtable->end_cert(&w->inner->vtable);
}

static unsigned net_x509_end_chain(const br_x509_class **ctx) {
    net_x509_ip_ctx *w = (net_x509_ip_ctx *)(void *)ctx;
    unsigned rc = w->inner->vtable->end_chain(&w->inner->vtable);
    if (rc == 0 && w->ip_len > 0 && !w->ip_matched) {
        return BR_ERR_X509_BAD_SERVER_NAME;
    }
    return rc;
}

static const br_x509_pkey *net_x509_get_pkey(const br_x509_class *const *ctx, unsigned *usages) {
    const net_x509_ip_ctx *w = (const net_x509_ip_ctx *)(const void *)ctx;
    if (w->ip_len > 0 && !w->ip_matched) {
        return NULL;
    }
    return w->inner->vtable->get_pkey(&w->inner->vtable, usages);
}

static const br_x509_class net_x509_ip_vtable = {
    sizeof(net_x509_ip_ctx),
    net_x509_start_chain,
    net_x509_start_cert,
    net_x509_append,
    net_x509_end_cert,
    net_x509_end_chain,
    net_x509_get_pkey,
};

/* Only you or root may have written the file or its folder. When ca_file is set,
 * anchors come strictly from that file with no fallback to system or built-in roots. */
static int load_anchors(pic_net *n, const char *ca_file) {
    const char *list[1 + sizeof system_bundles / sizeof system_bundles[0]];
    const char *env = getenv("SSL_CERT_FILE");
    size_t count = 0;
    const char *ca = getenv("PIC_CA"); /* "builtin": skip the system bundles */
    if (ca_file && *ca_file) {
        size_t len = 0;
        int rc;
        char *pem = pic_input_read(ca_file, ANCHORS_FILE_MAX, PIC_INPUT_TRUSTED, &len, NULL);
        if (!pem) {
            return errno == EPERM ? why(n, "%s is not trusted: not a regular file owned by you or root and writable only by its owner", ca_file)
                   : errno == EFBIG ? why(n, "%s is over %u bytes", ca_file, ANCHORS_FILE_MAX)
                                    : why(n, "cannot read %s: %s", ca_file, strerror(errno));
        }
        if (!(n->arena = malloc(ANCHORS_FILE_MAX + 1))) {
            free(pem);
            return why(n, "out of memory");
        }
        rc = parse_pem(n, (unsigned char *)pem, len, ca_file);
        free(pem);
        return rc;
    }
    if (env && env[0] == '/') {
        list[count++] = env;
    }
    for (size_t i = 0; !(ca && strcmp(ca, "builtin") == 0) && i < sizeof system_bundles / sizeof system_bundles[0]; i++) {
        list[count++] = system_bundles[i];
    }
    for (size_t i = 0; i < count; i++) {
        size_t len = 0;
        int rc;
        char *pem = pic_input_read(list[i], ANCHORS_FILE_MAX, PIC_INPUT_TRUSTED, &len, NULL);
        if (!pem) {
            if (errno == ENOENT) {
                continue;
            }
            return errno == EPERM ? why(n, "%s is not trusted: not a regular file owned by you or root and writable only by its owner", list[i])
                   : errno == EFBIG ? why(n, "%s is over %u bytes", list[i], ANCHORS_FILE_MAX)
                                    : why(n, "cannot read %s: %s", list[i], strerror(errno));
        }
        if (!(n->arena = malloc(ANCHORS_FILE_MAX + 1))) {
            free(pem);
            return why(n, "out of memory");
        }
        rc = parse_pem(n, (unsigned char *)pem, len, list[i]);
        free(pem);
        return rc;
    }
    /* No system bundle (a minimal host, or a VM with no userland): Mozilla's
     * roots as compiled in (tools/ca-bundle.sh). */
    {
        size_t total = 0, at = 0;
        unsigned char *pem;
        int rc;
        for (size_t i = 0; i < sizeof builtin_anchors / sizeof builtin_anchors[0]; i++) {
            total += strlen(builtin_anchors[i]);
        }
        if (total > ANCHORS_FILE_MAX || !(pem = malloc(total + 1)) || !(n->arena = malloc(ANCHORS_FILE_MAX + 1))) {
            return why(n, "no certificate file found and the built-in bundle does not fit");
        }
        for (size_t i = 0; i < sizeof builtin_anchors / sizeof builtin_anchors[0]; i++) {
            size_t l = strlen(builtin_anchors[i]);
            memcpy(pem + at, builtin_anchors[i], l);
            at += l;
        }
        rc = parse_pem(n, pem, total, "the built-in bundle");
        free(pem);
        return rc;
    }
}

/* ---- setup ------------------------------------------------------------------ */

pic_net *pic_net_new_ca(const char *ca_file, char *err, size_t cap) {
    static const uint16_t suites[] = {
        BR_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,       BR_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
        BR_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,       BR_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
        BR_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256, BR_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
    };
    static const struct {
        int id;
        const br_hash_class *impl;
    } hashes[] = {
        {br_sha224_ID, &br_sha224_vtable},
        {br_sha256_ID, &br_sha256_vtable},
        {br_sha384_ID, &br_sha384_vtable},
        {br_sha512_ID, &br_sha512_vtable},
    };
    unsigned char seed[32];
    int64_t wall = pic_platform_get()->wall_ns();
    time_t now = wall < 0 ? (time_t)-1 : (time_t)(wall / 1000000000);
    br_ssl_engine_context *eng;
    pic_net *n = calloc(1, sizeof *n);
    if (!n) {
        (void)snprintf(err, cap, "out of memory");
        return NULL;
    }
    n->fd = n->stop_fd = -1;
    if (load_anchors(n, ca_file) != 0) {
        (void)snprintf(err, cap, "%s", n->err);
        pic_net_free(n);
        return NULL;
    }
    if (pic_platform_get()->entropy(seed, sizeof seed) != 0 || now == (time_t)-1) {
        (void)snprintf(err, cap, "cannot get random bytes or the date for TLS: %s", strerror(errno));
        pic_net_free(n);
        return NULL;
    }
    eng = &n->cc.eng;
    br_ssl_client_zero(&n->cc);
    br_ssl_engine_set_versions(eng, BR_TLS12, BR_TLS12);
    br_ssl_engine_set_suites(eng, suites, sizeof suites / sizeof suites[0]);
    br_x509_minimal_init(&n->xc, &br_sha256_vtable, n->ta, n->anchors_n);
    br_ssl_engine_set_default_rsavrfy(eng);
    br_ssl_engine_set_default_ecdsa(eng);
    br_x509_minimal_set_rsa(&n->xc, br_ssl_engine_get_rsavrfy(eng));
    br_x509_minimal_set_ecdsa(&n->xc, br_ssl_engine_get_ec(eng), br_ssl_engine_get_ecdsa(eng));
    for (size_t i = 0; i < sizeof hashes / sizeof hashes[0]; i++) {
        br_ssl_engine_set_hash(eng, hashes[i].id, hashes[i].impl);
        br_x509_minimal_set_hash(&n->xc, hashes[i].id, hashes[i].impl);
    }
    n->xw.vtable = &net_x509_ip_vtable;
    n->xw.inner = &n->xc;
    br_ssl_engine_set_x509(eng, &n->xw.vtable);
    br_ssl_engine_set_prf_sha256(eng, &br_tls12_sha256_prf);
    br_ssl_engine_set_prf_sha384(eng, &br_tls12_sha384_prf);
    br_ssl_engine_set_default_aes_gcm(eng);
    br_ssl_engine_set_default_chapol(eng);
    br_ssl_engine_set_buffer(eng, n->iobuf, sizeof n->iobuf, 1);
    br_ssl_engine_inject_entropy(eng, seed, sizeof seed);
    memset(seed, 0, sizeof seed);
    /* BearSSL counts days from year 0; 719528 of them end in 1970. */
    br_x509_minimal_set_time(&n->xc, (uint32_t)(now / 86400 + 719528), (uint32_t)(now % 86400));
    return n;
}

pic_net *pic_net_new(char *err, size_t cap) { return pic_net_new_ca(NULL, err, cap); }

void pic_net_stop_fd(pic_net *n, int fd) { n->stop_fd = fd; }

void pic_net_limit_until(pic_net *n, long long deadline_ms) {
    n->limit = deadline_ms > 0 && (uint64_t)deadline_ms <= UINT64_MAX / 1000000u ? (uint64_t)deadline_ms * 1000000u : 0;
}

void pic_net_free(pic_net *n) {
    if (n) {
        pic_net_close(n);
        free(n->xw.leaf);
        free(n->arena);
        free(n);
    }
}

/* ---- name lookup and TCP ---------------------------------------------------- */

/* getaddrinfo has no time limit, so it runs in a thread that sends what it
 * found down a socket. Not a forked child: since macOS 26 the resolver uses
 * Objective-C, which aborts a child forked from a process with threads.
 * A lookup given up on is left to finish on its own; it owns its copy of
 * the name, and its writes to the closed socket fail without SIGPIPE. */
typedef struct {
    int fd;
    char host[256];
    char port[8];
} resolve_job;

static void resolve_send(int fd, const addr_rec *a) {
#ifdef MSG_NOSIGNAL
    (void)!send(fd, a, sizeof *a, MSG_NOSIGNAL);
#else
    (void)!send(fd, a, sizeof *a, 0);
#endif
}

static void *resolve_main(void *arg) {
    resolve_job *j = arg;
    struct addrinfo hints, *res = NULL;
    addr_rec a;
    memset(&hints, 0, sizeof hints);
    memset(&a, 0, sizeof a);
    hints.ai_socktype = SOCK_STREAM;
    a.err = getaddrinfo(j->host, j->port, &hints, &res);
    if (a.err != 0) {
        resolve_send(j->fd, &a);
    }
    for (const struct addrinfo *r = res; r; r = r->ai_next) {
        if (r->ai_addrlen > sizeof a.addr) {
            continue;
        }
        a.family = r->ai_family;
        a.socktype = r->ai_socktype;
        a.protocol = r->ai_protocol;
        a.len = (uint32_t)r->ai_addrlen;
        memcpy(&a.addr, r->ai_addr, r->ai_addrlen);
        resolve_send(j->fd, &a);
    }
    if (res) {
        freeaddrinfo(res);
    }
    close(j->fd);
    free(j);
    return NULL;
}

static int lookup(pic_net *n, const char *host, int port, addr_rec *addrs) {
    char p[8];
    int sv[2], count = -1;
    (void)snprintf(p, sizeof p, "%d", port);
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        return why(n, "cannot look up %s: %s", host, strerror(errno));
    }
    {
        resolve_job *j = calloc(1, sizeof *j);
        pthread_t th;
        pthread_attr_t at;
        int ok = 0, e = ENOMEM;
        if (j && strlen(host) < sizeof j->host) {
            j->fd = sv[1];
            (void)snprintf(j->host, sizeof j->host, "%s", host);
            (void)snprintf(j->port, sizeof j->port, "%s", p);
#ifdef SO_NOSIGPIPE
            {
                int one = 1;
                (void)setsockopt(sv[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
            }
#endif
            if (pthread_attr_init(&at) == 0) {
                (void)pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
                e = pthread_create(&th, &at, resolve_main, j);
                ok = e == 0;
                (void)pthread_attr_destroy(&at);
            }
        }
        if (!ok) {
            const char *msg = j && strlen(host) >= sizeof j->host ? "the name is too long" : strerror(e);
            free(j);
            close(sv[0]);
            close(sv[1]);
            return why(n, "cannot look up %s: %s", host, msg);
        }
    }
    {
        size_t got = 0;
        ssize_t r = 1;
        while (got < ADDRS_MAX * sizeof *addrs && r > 0) {
            if (wait_fd(n, sv[0], POLLIN, "the name lookup") != 0) {
                got = 0;
                r = -2;
                break;
            }
            r = read(sv[0], (char *)addrs + got, ADDRS_MAX * sizeof *addrs - got);
            if (r < 0 && errno == EINTR) {
                r = 1;
                continue;
            }
            got += r > 0 ? (size_t)r : 0;
        }
        if (r != -2) {
            count = got < sizeof *addrs   ? why(n, "the name lookup of %s gave no answer", host)
                    : addrs[0].err != 0 ? why(n, "cannot find %s: %s", host, gai_strerror(addrs[0].err))
                                        : (int)(got / sizeof *addrs);
        }
    }
    close(sv[0]); /* a lookup still busy finishes on its own and frees itself */
    return count;
}

static int try_addr(pic_net *n, const addr_rec *a, const char *host, int port) {
    int r, e = 0;
    socklen_t elen = sizeof e;
    n->fd = socket(a->family, a->socktype, a->protocol);
    if (n->fd < 0) {
        return why(n, "cannot connect to %s:%d: %s", host, port, strerror(errno));
    }
#ifdef SO_NOSIGPIPE
    {
        int one = 1;
        (void)setsockopt(n->fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    }
#endif
    if (fcntl(n->fd, F_SETFD, FD_CLOEXEC) != 0 || fcntl(n->fd, F_SETFL, fcntl(n->fd, F_GETFL) | O_NONBLOCK) != 0) {
        e = errno;
    } else {
        r = connect(n->fd, (const struct sockaddr *)&a->addr, (socklen_t)a->len);
        if (r != 0 && errno != EINPROGRESS) {
            e = errno;
        } else if (wait_fd(n, n->fd, POLLOUT, "the server") != 0) {
            pic_net_close(n);
            return -1;
        } else if (getsockopt(n->fd, SOL_SOCKET, SO_ERROR, &e, &elen) != 0) {
            e = errno;
        }
    }
    if (e != 0) {
        pic_net_close(n);
        return why(n, "cannot connect to %s:%d: %s", host, port, strerror(e));
    }
    return 0;
}

static int v4_public(const unsigned char *b) {
    unsigned a = b[0], c = b[1];
    if (a == 0 || a == 10 || a == 127 || a >= 224) {
        return 0;
    }
    if ((a == 100 && c >= 64 && c <= 127) || (a == 169 && c == 254) || (a == 172 && c >= 16 && c <= 31) ||
        (a == 192 && c == 168) || (a == 198 && (c == 18 || c == 19))) {
        return 0;
    }
    if (a == 192 && c == 0 && b[2] <= 2) { /* 192.0.0.0/24 and 192.0.2.0/24 */
        return 0;
    }
    if ((a == 192 && c == 88 && b[2] == 99) || (a == 198 && c == 51 && b[2] == 100) ||
        (a == 203 && c == 0 && b[2] == 113)) {
        return 0;
    }
    return 1;
}

int pic_net_addr_public(const struct sockaddr *sa) {
    if (sa->sa_family == AF_INET) {
        return v4_public((const unsigned char *)&((const struct sockaddr_in *)sa)->sin_addr);
    }
    if (sa->sa_family == AF_INET6) {
        const unsigned char *b = ((const struct sockaddr_in6 *)sa)->sin6_addr.s6_addr;
        static const unsigned char zero12[12];
        static const unsigned char mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
        static const unsigned char nat64[12] = {0, 0x64, 0xff, 0x9b};
        if (memcmp(b, mapped, 12) == 0 || memcmp(b, nat64, 12) == 0) {
            return v4_public(b + 12);
        }
        if (memcmp(b, zero12, 12) == 0) {
            return 0; /* ::, ::1 and the old IPv4-compatible form */
        }
        if (b[0] == 0x20 && b[1] == 0x02) {
            return v4_public(b + 2); /* 6to4 */
        }
        if ((b[0] & 0xe0) != 0x20) {
            return 0; /* only global unicast, 2000::/3: not fc00::/7, fe80::/10, ff00::/8, 100::/64 ... */
        }
        if (b[0] == 0x20 && b[1] == 0x01 && (b[2] == 0 || (b[2] == 0x0d && b[3] == 0xb8))) {
            return 0; /* Teredo 2001::/32 and documentation 2001:db8::/32 */
        }
        return 1;
    }
    return 0;
}

static int is_loopback_addr(const struct sockaddr *sa, int *port) {
    if (sa->sa_family == AF_INET) {
        const struct sockaddr_in *s = (const struct sockaddr_in *)sa;
        *port = ntohs(s->sin_port);
        return (ntohl(s->sin_addr.s_addr) >> 24) == 127;
    }
    if (sa->sa_family == AF_INET6) {
        static const unsigned char lo[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
        const struct sockaddr_in6 *s = (const struct sockaddr_in6 *)sa;
        *port = ntohs(s->sin6_port);
        return memcmp(s->sin6_addr.s6_addr, lo, 16) == 0;
    }
    return 0;
}

void pic_net_web(pic_net *n, int on, int loopback_port) {
    n->web = on;
    n->web_port = loopback_port;
}

int pic_net_refused(const pic_net *n) { return n->refused; }

static int is_loopback(const char *host) {
    return strcmp(host, "127.0.0.1") == 0 || strcmp(host, "localhost") == 0 || strcmp(host, "::1") == 0;
}

/* ---- BearSSL's transport ---------------------------------------------------- */

static int ll_read(void *ctx, unsigned char *buf, size_t len) {
    pic_net *n = ctx;
    for (;;) {
        ssize_t r;
        if (wait_fd(n, n->fd, POLLIN, "the server") != 0) {
            return -1;
        }
        r = recv(n->fd, buf, len, 0);
        if (r > 0) {
            return (int)r;
        }
        if (r == 0) {
            n->eof = 1;
            return why(n, "the server closed the connection");
        }
        if (errno != EINTR && errno != EAGAIN) {
            return why(n, "recv: %s", strerror(errno));
        }
    }
}

static int ll_write(void *ctx, const unsigned char *buf, size_t len) {
    pic_net *n = ctx;
    for (;;) {
        ssize_t r;
        if (wait_fd(n, n->fd, POLLOUT, "the server") != 0) {
            return -1;
        }
        r = send(n->fd, buf, len, SEND_FLAGS);
        if (r >= 0) {
            return (int)r;
        }
        if (errno != EINTR && errno != EAGAIN) {
            return why(n, "send: %s", strerror(errno));
        }
    }
}

static int tls_failure(pic_net *n, const char *step) {
    int e = br_ssl_engine_last_error(&n->cc.eng);
    if (e == BR_ERR_OK || e == BR_ERR_IO) {
        char cause[sizeof n->err];
        (void)snprintf(cause, sizeof cause, "%s", n->err); /* why writes n->err: not read and written at once */
        return why(n, "%s: %.200s", step, cause);
    }
    n->failed_tls = 1;
    if (e == BR_ERR_X509_EXPIRED) {
        return why(n, "%s: the server's certificate has expired or is not valid yet", step);
    }
    if (e == BR_ERR_X509_BAD_SERVER_NAME) {
        return why(n, "%s: the server's certificate is for another host name", step);
    }
    if (e == BR_ERR_X509_NOT_TRUSTED) {
        return why(n, "%s: the server's certificate is not signed by a trusted CA", step);
    }
    if (e >= BR_ERR_SEND_FATAL_ALERT) {
        return why(n, "%s: pic ended the handshake with TLS alert %d", step, e - BR_ERR_SEND_FATAL_ALERT);
    }
    if (e >= BR_ERR_RECV_FATAL_ALERT) {
        int alert = e - BR_ERR_RECV_FATAL_ALERT;
        return why(n, "%s: the server ended the handshake with TLS alert %d%s", step, alert,
                   alert == 70 ? " (protocol version): it may now require TLS 1.3, which BearSSL lacks"
                               : ": pic offers only TLS 1.2 with ECDHE and AES-GCM or ChaCha20-Poly1305");
    }
    return why(n, "%s: TLS error %d (BearSSL's code)", step, e);
}

/* ---- the connection ---------------------------------------------------------- */

int pic_net_connect(pic_net *n, const char *host, int port, int tls, int idle_seconds, int deadline_seconds) {
    addr_rec *addrs;
    int count;
    pic_net_close(n);
    n->eof = n->failed_tls = 0;
    n->refused = 0;
    n->err[0] = '\0';
    n->idle_ms = idle_seconds * 1000;
    n->t_start = now_ns();
    n->t_dns = n->t_tcp = n->t_tls = 0;
    n->deadline = n->t_start + (uint64_t)deadline_seconds * 1000000000u;
    if (n->limit && n->limit < n->deadline) {
        n->deadline = n->limit;
    }
    if (n->deadline <= n->t_start) {
        return why(n, "the request ran past its deadline");
    }
    if (!tls && !is_loopback(host) && !n->web) {
        return why(n, "refusing plain HTTP to %s: only loopback may skip TLS", host);
    }
    addrs = calloc(ADDRS_MAX, sizeof *addrs);
    if (!addrs) {
        return why(n, "out of memory");
    }
    count = lookup(n, host, port, addrs);
    if (count > 0) {
        n->t_dns = now_ns();
    }
    {
        int saved_idle = n->idle_ms;
        for (int i = 0; i < count && n->fd < 0; i++) {
            if (n->web) {
                const struct sockaddr *sa = (const struct sockaddr *)&addrs[i].addr;
                int lp;
                if (!pic_net_addr_public(sa) && !(n->web_port > 0 && is_loopback_addr(sa, &lp) && lp == n->web_port)) {
                    char shown[INET6_ADDRSTRLEN] = "?";
                    const void *raw = sa->sa_family == AF_INET ? (const void *)&((const struct sockaddr_in *)sa)->sin_addr
                                                               : (const void *)&((const struct sockaddr_in6 *)sa)->sin6_addr;
                    (void)inet_ntop(sa->sa_family, raw, shown, sizeof shown);
                    n->refused = 1;
                    why(n, "%s%s%s%s is not a public address (private, loopback, link-local, metadata or reserved)", host,
                        strcmp(host, shown) == 0 ? "" : " resolves to ", strcmp(host, shown) == 0 ? "" : shown,
                        strcmp(host, shown) == 0 ? "" : ", which");
                    continue;
                }
            }
            n->refused = 0;
            /* When multiple addresses exist (e.g. IPv6 + IPv4), split remaining setup time across
             * remaining addresses so one blackholed address cannot starve the fallback. */
            if (count - i > 1) {
                uint64_t now = now_ns();
                if (now >= n->deadline) {
                    (void)why(n, "the server: the request ran past its deadline");
                    break;
                }
                uint64_t rem64 = (n->deadline - now) / 1000000u;
                uint64_t slice64 = rem64 / (uint64_t)(count - i);
                if (slice64 < 1000u) {
                    slice64 = rem64 < 1000u ? rem64 : 1000u;
                }
                n->idle_ms = saved_idle > 0 && slice64 < (uint64_t)saved_idle ? (int)slice64 : saved_idle;
            } else {
                n->idle_ms = saved_idle;
            }
            (void)try_addr(n, &addrs[i], host, port);
        }
        n->idle_ms = saved_idle;
    }
    free(addrs);
    if (n->fd < 0) {
        return -1;
    }
    n->t_tcp = now_ns();
    n->tls = tls;
    if (tls) {
        /* Literal IP addresses are forbidden in TLS SNI (RFC 6066) and matched
         * against SubjectAltName iPAddress in net_x509_ip_ctx instead of dNSName.
         * A failed reset leaves the engine closed with its error, which the
         * handshake reports. */
        n->xw.ip_len = 0;
        if (inet_pton(AF_INET, host, n->xw.ip) == 1) {
            n->xw.ip_len = 4;
        } else if (inet_pton(AF_INET6, host, n->xw.ip) == 1) {
            n->xw.ip_len = 16;
        }
        (void)br_ssl_client_reset(&n->cc, n->xw.ip_len ? NULL : host, 0);
        br_sslio_init(&n->io, &n->cc.eng, ll_read, n, ll_write, n);
        if (br_sslio_flush(&n->io) != 0) {
            tls_failure(n, "the TLS handshake");
            pic_net_close(n);
            return -1;
        }
    }
    n->t_tls = now_ns();
    return 0;
}

void pic_net_set_idle(pic_net *n, int idle_seconds) { n->idle_ms = idle_seconds * 1000; }

void pic_net_set_deadline(pic_net *n, int deadline_seconds) {
    n->deadline = now_ns() + (uint64_t)deadline_seconds * 1000000000u;
    if (n->limit && n->limit < n->deadline) {
        n->deadline = n->limit;
    }
}

void pic_net_phases(const pic_net *n, long ms[3]) {
    uint64_t at[3] = {n->t_dns, n->t_tcp, n->t_tls}, from = n->t_start;
    for (int i = 0; i < 3; i++) {
        ms[i] = at[i] && from ? (long)((at[i] - from) / 1000000u) : -1;
        from = at[i] ? at[i] : from;
    }
}

int pic_net_write(pic_net *n, const void *bytes, size_t len) {
    if (n->tls) {
        if (br_sslio_write_all(&n->io, bytes, len) != 0 || br_sslio_flush(&n->io) != 0) {
            return tls_failure(n, "send the request");
        }
        return 0;
    }
    for (size_t off = 0; off < len;) {
        int r = ll_write(n, (const unsigned char *)bytes + off, len - off);
        if (r < 0) {
            return -1;
        }
        off += (size_t)r;
    }
    return 0;
}

long pic_net_read(pic_net *n, void *bytes, size_t cap) {
    int got;
    if (!n->tls) {
        got = ll_read(n, bytes, cap);
        return got > 0 ? got : n->eof ? 0 : -1;
    }
    got = br_sslio_read(&n->io, bytes, cap);
    if (got > 0) {
        return got;
    }
    if (br_ssl_engine_last_error(&n->cc.eng) == BR_ERR_OK) {
        return 0; /* the server closed TLS cleanly */
    }
    if (n->eof) {
        return why(n, "the server closed the connection without ending TLS");
    }
    return tls_failure(n, "read the reply");
}

void pic_net_close(pic_net *n) {
    if (n->fd >= 0) {
        close(n->fd);
        n->fd = -1;
    }
}

const char *pic_net_error(const pic_net *n) { return n->err; }
int pic_net_tls_failed(const pic_net *n) { return n->failed_tls; }
int pic_net_unclean_close(const pic_net *n) { return n->tls && n->eof; }
