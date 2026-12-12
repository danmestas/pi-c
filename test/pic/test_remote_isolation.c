/* Unit tests for 128-byte cache-line isolation of remote.c secret structs and
 * atomic O_NOFOLLOW + fstat + fdopen file reads in acp_wire.c. Includes pic-lib.c
 * directly so static structs and helpers are tested without changing visibility. */
#include "pic-lib.c"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { TEST_CACHE_LINE = 128 };

static int lines_disjoint(const void *a, size_t sa, const void *b, size_t sb) {
    uintptr_t a0 = (uintptr_t)a;
    uintptr_t a1 = a0 + sa - 1u;
    uintptr_t b0 = (uintptr_t)b;
    uintptr_t b1 = b0 + sb - 1u;
    uintptr_t la0 = a0 / TEST_CACHE_LINE;
    uintptr_t la1 = a1 / TEST_CACHE_LINE;
    uintptr_t lb0 = b0 / TEST_CACHE_LINE;
    uintptr_t lb1 = b1 / TEST_CACHE_LINE;
    return la1 < lb0 || lb1 < la0;
}

static int all_zero(const void *p, size_t n) {
    const unsigned char *b = p;
    for (size_t i = 0; i < n; i++) {
        if (b[i] != 0) {
            return 0;
        }
    }
    return 1;
}

static void test_rmt_state_and_sess_isolation(void) {
    rmt_state st;
    size_t nsess = sizeof st.sess / sizeof st.sess[0];
    memset(&st, 0, sizeof st);
    assert(((uintptr_t)&st % TEST_CACHE_LINE) == 0);
    assert(((uintptr_t)&st.k % TEST_CACHE_LINE) == 0);
    assert((sizeof st.k % TEST_CACHE_LINE) == 0);

    assert(lines_disjoint(&st.k, sizeof st.k, &st.o, sizeof st.o));
    assert(lines_disjoint(&st.k, sizeof st.k, &st.r, sizeof st.r));
    assert(lines_disjoint(&st.k, sizeof st.k, &st.devs, sizeof st.devs));
    assert(lines_disjoint(&st.k, sizeof st.k, &st.js, sizeof st.js));
    assert(lines_disjoint(&st.k, sizeof st.k, &st.offer, sizeof st.offer));
    assert(lines_disjoint(&st.k, sizeof st.k, &st.offer_str, sizeof st.offer_str));
    assert(lines_disjoint(&st.k, sizeof st.k, &st.held, sizeof st.held));
    assert(lines_disjoint(&st.k, sizeof st.k, &st.names, sizeof st.names));
    assert(lines_disjoint(&st.k, sizeof st.k, &st.folders, sizeof st.folders));

    assert(((uintptr_t)&st.sess[0] % TEST_CACHE_LINE) == 0);
    assert((sizeof(rmt_sess) % TEST_CACHE_LINE) == 0);
    assert(nsess > 0);
    for (size_t i = 0; i < nsess; i++) {
        rmt_sess *s = &st.sess[i];
        assert(((uintptr_t)s % TEST_CACHE_LINE) == 0);
        assert(((uintptr_t)&s->sec % TEST_CACHE_LINE) == 0);
        assert(sizeof s->sec == TEST_CACHE_LINE);
        assert(lines_disjoint(&s->sec, sizeof s->sec, &s->msg.buf, sizeof s->msg.buf));
        assert(lines_disjoint(&s->sec, sizeof s->sec, &st.devs, sizeof st.devs));
        assert(lines_disjoint(&s->sec, sizeof s->sec, &st.js, sizeof st.js));
        if (i > 0) {
            assert(lines_disjoint(&s->sec, sizeof s->sec, &st.sess[i - 1].msg.buf, sizeof st.sess[i - 1].msg.buf));
        }
    }

    memset(&st.sess[0].sec, 0xA5, sizeof st.sess[0].sec);
    st.sess[0].msg.buf = malloc(64);
    assert(st.sess[0].msg.buf != NULL);
    st.sess[0].msg.len = 64;
    st.sess[0].used = 1;
    rmt_sess_clear(&st.sess[0]);
    assert(all_zero(&st.sess[0].sec, sizeof st.sess[0].sec));
    assert(st.sess[0].msg.buf == NULL);
    assert(st.sess[0].used == 0);

    puts("ok remote.c rmt_state.k and rmt_sess 128-byte cache-line isolation");
}

static void test_rmt_offer_isolation_and_lifecycle(void) {
    rmt_offer stack_of;
    rmt_offer *heap_of;

    memset(&stack_of, 0, sizeof stack_of);
    assert(((uintptr_t)&stack_of % TEST_CACHE_LINE) == 0);
    assert(((uintptr_t)&stack_of.sec % TEST_CACHE_LINE) == 0);
    assert(sizeof stack_of.sec == TEST_CACHE_LINE);
    assert((sizeof(rmt_offer) % TEST_CACHE_LINE) == 0);
    assert(lines_disjoint(&stack_of.sec, sizeof stack_of.sec, &stack_of.lane.q, sizeof stack_of.lane.q));
    assert(lines_disjoint(&stack_of.sec, sizeof stack_of.sec, &stack_of.msg.buf, sizeof stack_of.msg.buf));

    heap_of = rmt_offer_alloc();
    assert(heap_of != NULL);
    assert(((uintptr_t)heap_of % TEST_CACHE_LINE) == 0);
    assert(((uintptr_t)&heap_of->sec % TEST_CACHE_LINE) == 0);
    assert(lines_disjoint(&heap_of->sec, sizeof heap_of->sec, &heap_of->lane.q, sizeof heap_of->lane.q));
    assert(lines_disjoint(&heap_of->sec, sizeof heap_of->sec, &heap_of->msg.buf, sizeof heap_of->msg.buf));

    memset(&heap_of->sec, 0x5A, sizeof heap_of->sec);
    (void)snprintf(heap_of->url, sizeof heap_of->url, "https://example.invalid/#p1.secret");
    (void)snprintf(heap_of->qr_url, sizeof heap_of->qr_url, "https://example.invalid/#c.secret");
    (void)snprintf(heap_of->code, sizeof heap_of->code, "ABCDE-FGHIJ");
    heap_of->msg.buf = malloc(32);
    heap_of->lane.q = calloc(2, sizeof *heap_of->lane.q);
    assert(heap_of->msg.buf != NULL && heap_of->lane.q != NULL);

    rmt_offer_free(heap_of);
    assert(all_zero(&heap_of->sec, sizeof heap_of->sec));
    assert(all_zero(heap_of->url, sizeof heap_of->url));
    assert(all_zero(heap_of->qr_url, sizeof heap_of->qr_url));
    assert(all_zero(heap_of->code, sizeof heap_of->code));
    assert(heap_of->msg.buf == NULL);
    assert(heap_of->lane.q == NULL);
    free(heap_of);

    puts("ok remote.c rmt_offer 128-byte cache-line isolation and wipe/free");
}

static void test_acp_open_nofollow_and_read(void) {
    const char *home = getenv("HOME");
    char tmpl[PATH_MAX], ws[PATH_MAX], sub[PATH_MAX];
    char outside[PATH_MAX], reg[PATH_MAX], empty[PATH_MAX], fifo[PATH_MAX];
    char link_in[PATH_MAX], link_out[PATH_MAX], dangling[PATH_MAX];
    char err[256];
    struct stat st;
    FILE *fp;
    int fd;
    char *content = NULL;
    size_t clen = 0;

    assert(home && home[0]);
    (void)snprintf(tmpl, sizeof tmpl, "%s/acp-nofollow.XXXXXX", home);
    assert(mkdtemp(tmpl) != NULL);

    (void)snprintf(ws, sizeof ws, "%s/ws", tmpl);
    (void)snprintf(sub, sizeof sub, "%s/sub", ws);
    (void)snprintf(outside, sizeof outside, "%s/outside.txt", tmpl);
    (void)snprintf(reg, sizeof reg, "%s/regular.txt", ws);
    (void)snprintf(empty, sizeof empty, "%s/empty.txt", ws);
    (void)snprintf(fifo, sizeof fifo, "%s/pipe", ws);
    (void)snprintf(link_in, sizeof link_in, "%s/link_in", ws);
    (void)snprintf(link_out, sizeof link_out, "%s/link_out", ws);
    (void)snprintf(dangling, sizeof dangling, "%s/dangling", ws);

    assert(mkdir(ws, 0700) == 0);
    assert(mkdir(sub, 0700) == 0);

    fp = fopen(outside, "wb");
    assert(fp != NULL);
    fputs("secret outside\n", fp);
    fclose(fp);

    fp = fopen(reg, "wb");
    assert(fp != NULL);
    fputs("line1\nline2\nline3\n", fp);
    fclose(fp);

    fp = fopen(empty, "wb");
    assert(fp != NULL);
    fclose(fp);

    assert(mkfifo(fifo, 0600) == 0);
    assert(symlink(reg, link_in) == 0);
    assert(symlink(outside, link_out) == 0);
    assert(symlink("missing.txt", dangling) == 0);

    /* Direct atomic open checks: O_NOFOLLOW, O_CLOEXEC, O_NONBLOCK + fstat S_ISREG. */
    err[0] = '\0';
    fd = aw_open_regular_nofollow(reg, &st, err, sizeof err);
    assert(fd >= 0);
    assert(S_ISREG(st.st_mode));
    assert(st.st_size == 18);
    assert((fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0);
    assert(close(fd) == 0);

    errno = 0;
    err[0] = '\0';
    fd = aw_open_regular_nofollow(link_in, &st, err, sizeof err);
    assert(fd < 0);
    assert(errno == ELOOP);

    errno = 0;
    err[0] = '\0';
    fd = aw_open_regular_nofollow(link_out, &st, err, sizeof err);
    assert(fd < 0);
    assert(errno == ELOOP);

    err[0] = '\0';
    fd = aw_open_regular_nofollow(dangling, &st, err, sizeof err);
    assert(fd < 0);

    err[0] = '\0';
    fd = aw_open_regular_nofollow(sub, &st, err, sizeof err);
    assert(fd < 0);
    assert(strstr(err, "not a regular file") != NULL);

    err[0] = '\0';
    fd = aw_open_regular_nofollow(fifo, &st, err, sizeof err);
    assert(fd < 0);
    assert(strstr(err, "not a regular file") != NULL);

    /* Public pic_acp_fs_read_file checks. */
    assert(pic_acp_fs_read_file(ws, "regular.txt", 0, 0, &content, &clen, err, sizeof err) == 0);
    assert(content != NULL && clen == 18 && strcmp(content, "line1\nline2\nline3\n") == 0);
    free(content);
    content = NULL;

    assert(pic_acp_fs_read_file(ws, "regular.txt", 2, 1, &content, &clen, err, sizeof err) == 0);
    assert(content != NULL && clen == 6 && strcmp(content, "line2\n") == 0);
    free(content);
    content = NULL;

    assert(pic_acp_fs_read_file(ws, "empty.txt", 0, 0, &content, &clen, err, sizeof err) == 0);
    assert(content != NULL && clen == 0 && content[0] == '\0');
    free(content);
    content = NULL;

    err[0] = '\0';
    assert(pic_acp_fs_read_file(ws, "sub", 0, 0, &content, &clen, err, sizeof err) == -1);
    assert(content == NULL && strstr(err, "not a regular file") != NULL);

    err[0] = '\0';
    assert(pic_acp_fs_read_file(ws, "pipe", 0, 0, &content, &clen, err, sizeof err) == -1);
    assert(content == NULL && strstr(err, "not a regular file") != NULL);

    err[0] = '\0';
    assert(pic_acp_fs_read_file(ws, "link_out", 0, 0, &content, &clen, err, sizeof err) == -1);
    assert(content == NULL && strstr(err, "escapes workspace") != NULL);

    err[0] = '\0';
    assert(pic_acp_fs_read_file(ws, "dangling", 0, 0, &content, &clen, err, sizeof err) == -1);
    assert(content == NULL);

    (void)unlink(dangling);
    (void)unlink(link_out);
    (void)unlink(link_in);
    (void)unlink(fifo);
    (void)unlink(empty);
    (void)unlink(reg);
    (void)unlink(outside);
    (void)rmdir(sub);
    (void)rmdir(ws);
    (void)rmdir(tmpl);

    puts("ok acp_wire.c atomic O_NOFOLLOW open and pic_acp_fs_read_file");
}

int main(void) {
    test_rmt_state_and_sess_isolation();
    test_rmt_offer_isolation_and_lifecycle();
    test_acp_open_nofollow_and_read();
    puts("PASS: remote.c cache-line isolation and acp_wire.c atomic file read");
    return 0;
}
