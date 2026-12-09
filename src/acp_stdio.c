/* The ACP stdio transport on a host (acp_wire.h's pipe seam): spawns a harness process in its own
 * process group with pre-fork augmented PATH (async-signal-safe child), NDJSON lines over O_CLOEXEC
 * stdin/stdout pipes, bounded 32 MB line cap, bounded stderr diagnostic ring, poll() with stop_fd,
 * and clean shutdown (close stdin -> SIGTERM -> SIGKILL to process group -> waitpid). */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "acp_stdio.h"
#include "net.h"
#include "pic.h"
#include "platform.h"

extern char **environ;

#define AS_LINE_CAP (32u << 20)
#define AS_STDERR_KEEP 1024

struct pic_acp_pipe {
    pid_t pid;
    int in, out, err;
    char *buf;
    size_t len, cap;
    char tail[AS_STDERR_KEEP + 1];
    size_t tail_len;
    long long proc;
    char name[80];
};

static long long as_now(void) {
    struct timespec t;
    (void)clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static char *as_home(const char *s) {
    const char *home = getenv("HOME");
    char *out;
    size_t cap;
    if (strncmp(s, "~/", 2) != 0 || !home) {
        return strdup(s);
    }
    cap = strlen(home) + strlen(s);
    if ((out = malloc(cap))) {
        (void)snprintf(out, cap, "%s%s", home, s + 1);
    }
    return out;
}

static void as_keep_stderr(pic_acp_pipe *p) {
    char b[512];
    ssize_t n;
    if (p->err < 0) {
        return;
    }
    for (;;) {
        n = read(p->err, b, sizeof b);
        if (n > 0) {
            for (ssize_t i = 0; i < n; i++) {
                if (b[i] == '\0') {
                    continue;
                }
                if (p->tail_len == AS_STDERR_KEEP) {
                    memmove(p->tail, p->tail + 1, AS_STDERR_KEEP - 1);
                    p->tail_len--;
                }
                p->tail[p->tail_len++] = (b[i] == '\n' || b[i] == '\r') ? ' ' : b[i];
            }
        } else if (n == 0) {
            close(p->err);
            p->err = -1;
            break;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        } else {
            close(p->err);
            p->err = -1;
            break;
        }
    }
    p->tail[p->tail_len] = '\0';
}

static void as_free_envp(char **envp) {
    if (!envp) {
        return;
    }
    for (size_t i = 0; envp[i]; i++) {
        free(envp[i]);
    }
    free(envp);
}

/* Builds a complete child environment pre-fork (async-signal-safe child): starts from environ,
 * augments PATH via pic_host_path(1, ...) if needed, and applies any extra NAME=VALUE entries. */
static char **as_build_envp(const char *const *extra) {
    char path_val[4096];
    int use_path = pic_host_path(1, path_val, sizeof path_val) == 1;
    size_t nbase = 0, nextra = 0, cap, n = 0;
    char **out;
    if (environ) {
        while (environ[nbase]) {
            nbase++;
        }
    }
    if (extra) {
        while (extra[nextra]) {
            nextra++;
        }
    }
    cap = nbase + nextra + 2;
    if (!(out = calloc(cap, sizeof *out))) {
        return NULL;
    }
    for (size_t i = 0; i < nbase; i++) {
        if (use_path && strncmp(environ[i], "PATH=", 5) == 0) {
            continue;
        }
        if (!(out[n] = strdup(environ[i]))) {
            as_free_envp(out);
            return NULL;
        }
        n++;
    }
    if (use_path) {
        size_t plen = strlen(path_val) + 6;
        char *entry = malloc(plen);
        if (!entry) {
            as_free_envp(out);
            return NULL;
        }
        (void)snprintf(entry, plen, "PATH=%s", path_val);
        out[n++] = entry;
    }
    for (size_t i = 0; i < nextra; i++) {
        const char *eq = strchr(extra[i], '=');
        size_t klen;
        int replaced = 0;
        if (!eq || eq == extra[i]) {
            continue;
        }
        klen = (size_t)(eq - extra[i]) + 1; /* include '=' */
        for (size_t j = 0; j < n; j++) {
            if (strncmp(out[j], extra[i], klen) == 0) {
                char *copy = strdup(extra[i]);
                if (!copy) {
                    as_free_envp(out);
                    return NULL;
                }
                free(out[j]);
                out[j] = copy;
                replaced = 1;
                break;
            }
        }
        if (!replaced) {
            if (!(out[n] = strdup(extra[i]))) {
                as_free_envp(out);
                return NULL;
            }
            n++;
        }
    }
    out[n] = NULL;
    return out;
}

static void as_stop(pic_acp_pipe *p) {
    int status = 0, done = 0;
    if (!p) {
        return;
    }
    if (p->in >= 0) {
        close(p->in);
        p->in = -1;
    }
    if (p->pid > 0) {
        for (int step = 0; step < 3 && !done; step++) {
            long long until = as_now() + (step == 0 ? 250 : step == 1 ? 500 : 1000);
            if (step == 1) {
                (void)kill(-p->pid, SIGTERM);
            } else if (step == 2) {
                (void)kill(-p->pid, SIGKILL);
            }
            while (!done && as_now() < until) {
                pid_t w = waitpid(p->pid, &status, WNOHANG);
                if (w == p->pid || (w < 0 && errno != EINTR)) {
                    done = 1;
                } else {
                    struct timespec nap = {0, 20000000};
                    (void)nanosleep(&nap, NULL);
                }
            }
        }
        if (!done) {
            (void)kill(-p->pid, SIGKILL);
            while (waitpid(p->pid, &status, 0) < 0 && errno == EINTR) {
            }
            done = 1;
        }
        if (p->proc >= 0 && pic_proc_sink_get()) {
            pic_proc_sink_get()->end(p->proc, done && WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                                     done && WIFSIGNALED(status) ? WTERMSIG(status) : 0);
        }
    }
    if (p->out >= 0) {
        close(p->out);
    }
    if (p->err >= 0) {
        close(p->err);
    }
    free(p->buf);
    free(p);
}

static pic_acp_pipe *as_start(const char *const *argv_in, const char *const *env, const char *cwd_in, char *err,
                              size_t errcap) {
    int in[2] = {-1, -1}, out[2] = {-1, -1}, er[2] = {-1, -1}, ready[2] = {-1, -1};
    pic_acp_pipe *p = calloc(1, sizeof *p);
    char *cwd = NULL, **argv = NULL, **child_env = NULL, why[256];
    size_t argc = 0;
    ssize_t got;
    if (!p) {
        (void)snprintf(err, errcap, "out of memory");
        return NULL;
    }
    p->in = p->out = p->err = -1;
    p->proc = -1;
    if (!argv_in || !argv_in[0] || !argv_in[0][0]) {
        (void)snprintf(err, errcap, "empty harness command");
        goto fail;
    }
    (void)snprintf(p->name, sizeof p->name, "%s", argv_in[0]);
    while (argv_in[argc]) {
        argc++;
    }
    if (!(argv = calloc(argc + 1, sizeof *argv)) || (cwd_in && *cwd_in && !(cwd = as_home(cwd_in)))) {
        goto oom;
    }
    for (size_t i = 0; i < argc; i++) {
        if (!(argv[i] = as_home(argv_in[i]))) {
            goto oom;
        }
    }
    if (!(child_env = as_build_envp(env))) {
        goto oom;
    }
    if (pipe(in) != 0 || pipe(out) != 0 || pipe(er) != 0 || pipe(ready) != 0) {
        if (err && errcap) {
            (void)snprintf(err, errcap, "cannot make pipes for %s: %s", p->name, strerror(errno));
        }
        goto fail;
    }
    for (int i = 0; i < 2; i++) {
        (void)fcntl(in[i], F_SETFD, FD_CLOEXEC);
        (void)fcntl(out[i], F_SETFD, FD_CLOEXEC);
        (void)fcntl(er[i], F_SETFD, FD_CLOEXEC);
        (void)fcntl(ready[i], F_SETFD, FD_CLOEXEC);
    }
    {
        long max_fd = sysconf(_SC_OPEN_MAX);
        if (max_fd < 256) {
            max_fd = 256;
        } else if (max_fd > 65536) {
            max_fd = 65536;
        }
        p->pid = fork();
        if (p->pid < 0) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "cannot start %s: %s", p->name, strerror(errno));
            }
            goto fail;
        }
        if (p->pid == 0) {
            /* Async-signal-safe child setup only: environ and max_fd were prepared pre-fork. */
            (void)setpgid(0, 0);
            (void)signal(SIGPIPE, SIG_DFL);
            (void)signal(SIGINT, SIG_DFL);
            (void)signal(SIGTERM, SIG_DFL);
            (void)dup2(in[0], 0);
            (void)dup2(out[1], 1);
            (void)dup2(er[1], 2);
            (void)fcntl(0, F_SETFD, 0);
            (void)fcntl(1, F_SETFD, 0);
            (void)fcntl(2, F_SETFD, 0);
            for (int fd = 3; fd < (int)max_fd; fd++) {
                if (fd != ready[1]) {
                    (void)close(fd);
                }
            }
            if (cwd && chdir(cwd) != 0) {
                const char *msg = "cannot enter working directory";
                (void)!write(ready[1], msg, strlen(msg));
                _exit(127);
            }
            environ = child_env;
            execvp(argv[0], argv);
            {
                const char *msg = "cannot execute harness command";
                (void)!write(ready[1], msg, strlen(msg));
            }
            _exit(127);
        }
    }
    (void)setpgid(p->pid, p->pid);
    close(in[0]);
    close(out[1]);
    close(er[1]);
    close(ready[1]);
    in[0] = out[1] = er[1] = ready[1] = -1;
    p->in = in[1];
    p->out = out[0];
    p->err = er[0];
    (void)fcntl(p->in, F_SETFD, FD_CLOEXEC);
    (void)fcntl(p->out, F_SETFD, FD_CLOEXEC);
    (void)fcntl(p->err, F_SETFD, FD_CLOEXEC);
    (void)fcntl(p->err, F_SETFL, O_NONBLOCK);
    while ((got = read(ready[0], why, sizeof why - 1)) < 0 && errno == EINTR) {
    }
    close(ready[0]);
    ready[0] = -1;
    if (got > 0) {
        why[got] = '\0';
        (void)snprintf(err, errcap, "%s: %s", argv[0], why);
        goto fail;
    }
    if (pic_proc_sink_get()) {
        char command[512] = "";
        for (size_t i = 0; i < argc; i++) {
            size_t have = strlen(command);
            (void)snprintf(command + have, sizeof command - have, "%s%s", i ? " " : "", argv[i]);
        }
        p->proc = pic_proc_sink_get()->start("acp", command, (long)p->pid, (long)p->pid);
    }
    for (size_t i = 0; i < argc; i++) {
        free(argv[i]);
    }
    free(argv);
    free(cwd);
    as_free_envp(child_env);
    return p;
oom:
    (void)snprintf(err, errcap, "out of memory");
fail:
    for (int i = 0; i < 2; i++) {
        if (in[i] >= 0) {
            close(in[i]);
        }
        if (out[i] >= 0) {
            close(out[i]);
        }
        if (er[i] >= 0) {
            close(er[i]);
        }
        if (ready[i] >= 0) {
            close(ready[i]);
        }
    }
    p->in = p->out = p->err = -1;
    for (size_t i = 0; argv && i < argc; i++) {
        free(argv[i]);
    }
    free(argv);
    free(cwd);
    as_free_envp(child_env);
    if (p->pid > 0) {
        (void)kill(-p->pid, SIGKILL);
        while (waitpid(p->pid, NULL, 0) < 0 && errno == EINTR) {
        }
        p->pid = 0;
    }
    as_stop(p);
    return NULL;
}

/* Writes LINE + '\n' to child stdin; callers ignore SIGPIPE (main.c) so EPIPE is handled cleanly. */
static int as_send(pic_acp_pipe *p, const char *line, size_t n, char *err, size_t errcap) {
    const char *parts[2] = {line, "\n"};
    size_t lens[2] = {n, 1};
    for (int k = 0; k < 2; k++) {
        const char *b = parts[k];
        size_t left = lens[k];
        while (left > 0) {
            ssize_t w = write(p->in, b, left);
            if (w < 0 && errno == EINTR) {
                continue;
            }
            if (w <= 0) {
                char clean_tail[320] = "";
                as_keep_stderr(p);
                pic_acp_sanitize(p->tail, clean_tail, sizeof clean_tail, 300);
                if (err && errcap) {
                    (void)snprintf(err, errcap, "%s is not running%s%s", p->name, clean_tail[0] ? "; it said: " : "",
                                   clean_tail);
                }
                return -1;
            }
            b += w;
            left -= (size_t)w;
        }
    }
    return 0;
}

static int as_stop_ready(int stop_fd) {
    struct pollfd pfd;
    if (stop_fd < 0) {
        return 0;
    }
    pfd.fd = stop_fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    return poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0;
}

static char *as_recv(pic_acp_pipe *p, int timeout_ms, int stop_fd, int *stopped, char *err, size_t errcap) {
    long long limit_ms = timeout_ms < 0 ? -1 : (timeout_ms > 0 ? (long long)timeout_ms : 30000);
    long long idle_end = limit_ms > 0 ? as_now() + limit_ms : 0;
    if (stopped) {
        *stopped = 0;
    }
    for (;;) {
        char *nl;
        struct pollfd fds[3];
        nfds_t nfds = 2;
        int wait_ms, r;
        if (pic_interrupted) {
            if (stopped) {
                *stopped = 1;
            }
            if (err && errcap) {
                (void)snprintf(err, errcap, "interrupted");
            }
            return NULL;
        }
        if (as_stop_ready(stop_fd)) {
            if (stopped) {
                *stopped = 1;
            }
            if (err && errcap) {
                (void)snprintf(err, errcap, "stopped");
            }
            return NULL;
        }
        nl = p->buf ? memchr(p->buf, '\n', p->len) : NULL;
        if (nl) {
            size_t n = (size_t)(nl - p->buf);
            char *line = malloc(n + 1);
            if (!line) {
                if (err && errcap) {
                    (void)snprintf(err, errcap, "out of memory");
                }
                return NULL;
            }
            memcpy(line, p->buf, n);
            line[n] = '\0';
            if (n && line[n - 1] == '\r') {
                line[n - 1] = '\0';
            }
            memmove(p->buf, nl + 1, p->len - n - 1);
            p->len -= n + 1;
            return line;
        }
        if (limit_ms > 0) {
            long long rem = idle_end - as_now();
            if (rem <= 0) {
                if (err && errcap) {
                    (void)snprintf(err, errcap, "timed out (no answer within %lld ms)", limit_ms);
                }
                return NULL;
            }
            wait_ms = rem > 200 ? 200 : (int)rem;
        } else {
            wait_ms = 200;
        }
        fds[0].fd = p->out;
        fds[0].events = POLLIN;
        fds[0].revents = 0;
        fds[1].fd = p->err; /* -1 once stderr reached EOF; poll() ignores negative fds */
        fds[1].events = POLLIN;
        fds[1].revents = 0;
        if (stop_fd >= 0) {
            fds[2].fd = stop_fd;
            fds[2].events = POLLIN;
            fds[2].revents = 0;
            nfds = 3;
        }
        r = poll(fds, nfds, wait_ms);
        if (r < 0 && errno != EINTR) {
            if (err && errcap) {
                (void)snprintf(err, errcap, "%s", strerror(errno));
            }
            return NULL;
        }
        if (r > 0 && stop_fd >= 0 && (fds[2].revents & (POLLIN | POLLHUP | POLLERR))) {
            if (stopped) {
                *stopped = 1;
            }
            if (err && errcap) {
                (void)snprintf(err, errcap, "stopped");
            }
            return NULL;
        }
        if (r > 0 && p->err >= 0 && fds[1].revents) {
            as_keep_stderr(p);
        }
        if (r > 0 && fds[0].revents) {
            ssize_t got;
            if (p->len >= AS_LINE_CAP) {
                if (err && errcap) {
                    (void)snprintf(err, errcap, "%s wrote a line longer than %u MB", p->name, AS_LINE_CAP >> 20);
                }
                return NULL;
            }
            if (p->len + 65536 + 1 > p->cap) {
                size_t cap = p->cap ? p->cap * 2 : 65536 + 1;
                char *grown;
                if (cap > AS_LINE_CAP + 65536 + 1) {
                    cap = AS_LINE_CAP + 65536 + 1;
                }
                if (!(grown = realloc(p->buf, cap))) {
                    if (err && errcap) {
                        (void)snprintf(err, errcap, "out of memory");
                    }
                    return NULL;
                }
                p->buf = grown;
                p->cap = cap;
            }
            got = read(p->out, p->buf + p->len, 65536);
            if (got > 0) {
                p->len += (size_t)got;
                if (p->len > AS_LINE_CAP && !memchr(p->buf, '\n', AS_LINE_CAP)) {
                    if (err && errcap) {
                        (void)snprintf(err, errcap, "%s wrote a line longer than %u MB", p->name, AS_LINE_CAP >> 20);
                    }
                    return NULL;
                }
                if (limit_ms > 0) {
                    idle_end = as_now() + limit_ms;
                }
            } else if (got == 0 || errno != EINTR) {
                char clean_tail[320] = "";
                as_keep_stderr(p);
                pic_acp_sanitize(p->tail, clean_tail, sizeof clean_tail, 300);
                if (err && errcap) {
                    (void)snprintf(err, errcap, "%s exited%s%s", p->name, clean_tail[0] ? "; it said: " : "", clean_tail);
                }
                return NULL;
            }
        }
    }
}

const pic_acp_pipe_ops pic_acp_host_pipes = {as_start, as_send, as_recv, as_stop};
