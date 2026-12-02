/* Reading inputs that are files by nature (see input.h). */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "input.h"
#include "platform.h"

static int trusted(const struct stat *st) { return (st->st_uid == getuid() || st->st_uid == 0) && (st->st_mode & 022) == 0; }

char *pic_input_read(const char *path, size_t max, int flags, size_t *len, int *truncated) {
    return pic_platform_get()->input_read(path, max, flags, len, truncated);
}

int pic_input_list_host(const char *dir, int (*fn)(void *ctx, const char *name), void *ctx) {
    DIR *d = opendir(dir);
    struct dirent *e;
    if (!d) {
        return -1;
    }
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0 && fn(ctx, e->d_name) != 0) {
            break;
        }
    }
    closedir(d);
    return 0;
}

char *pic_input_read_host(const char *path, size_t max, int flags, size_t *len, int *truncated) {
    struct stat st, dst;
    char *buf;
    size_t got = 0;
    int fd;
    *len = 0;
    if (truncated) {
        *truncated = 0;
    }
    fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        return NULL;
    }
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        errno = ENOENT;
        return NULL;
    }
    if (flags & PIC_INPUT_TRUSTED) {
        char dir[4096];
        const char *slash = strrchr(path, '/');
        (void)snprintf(dir, sizeof dir, "%.*s", slash ? (int)(slash - path) + 1 : 1, slash ? path : ".");
        if (!trusted(&st) || stat(dir, &dst) != 0 || !trusted(&dst)) {
            close(fd);
            errno = EPERM;
            return NULL;
        }
    }
    if (!(buf = malloc(max + 2))) {
        close(fd);
        errno = ENOMEM;
        return NULL;
    }
    for (;;) { /* one byte past max tells "over" from "exactly max" */
        ssize_t n = read(fd, buf + got, max + 1 - got);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0) {
            int e = errno;
            close(fd);
            free(buf);
            errno = e;
            return NULL;
        }
        got += (size_t)n;
        if (n == 0 || got > max) {
            break;
        }
    }
    close(fd);
    if (got > max) {
        if (!(flags & PIC_INPUT_TRUNCATE)) {
            free(buf);
            errno = EFBIG;
            return NULL;
        }
        got = max;
        if (truncated) {
            *truncated = 1;
        }
    }
    buf[got] = '\0';
    *len = got;
    return buf;
}

size_t pic_utf8_step(const char *s, size_t n, int *valid) {
    unsigned char b0;
    *valid = 0;
    if (!s || n == 0) {
        return 0;
    }
    b0 = (unsigned char)s[0];
    if (b0 >= 0x01 && b0 <= 0x7F) {
        *valid = 1;
        return 1;
    }
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        if (n >= 2 && ((unsigned char)s[1] & 0xC0) == 0x80) {
            *valid = 1;
            return 2;
        }
        return 1;
    }
    if (b0 >= 0xE0 && b0 <= 0xEF) {
        unsigned char lo = b0 == 0xE0 ? 0xA0 : 0x80;
        unsigned char hi = b0 == 0xED ? 0x9F : 0xBF;
        if (n >= 2 && (unsigned char)s[1] >= lo && (unsigned char)s[1] <= hi) {
            if (n >= 3 && ((unsigned char)s[2] & 0xC0) == 0x80) {
                *valid = 1;
                return 3;
            }
            return 2;
        }
        return 1;
    }
    if (b0 >= 0xF0 && b0 <= 0xF4) {
        unsigned char lo = b0 == 0xF0 ? 0x90 : 0x80;
        unsigned char hi = b0 == 0xF4 ? 0x8F : 0xBF;
        if (n >= 2 && (unsigned char)s[1] >= lo && (unsigned char)s[1] <= hi) {
            if (n >= 3 && ((unsigned char)s[2] & 0xC0) == 0x80) {
                if (n >= 4 && ((unsigned char)s[3] & 0xC0) == 0x80) {
                    *valid = 1;
                    return 4;
                }
                return 3;
            }
            return 2;
        }
        return 1;
    }
    return 1;
}

int pic_utf8_valid(const char *s, size_t n) {
    size_t i = 0;
    if (n == 0) {
        return 1;
    }
    if (!s) {
        return 0;
    }
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 0x01 && c <= 0x7F) {
            i++;
        } else {
            int ok = 0;
            size_t step = pic_utf8_step(s + i, n - i, &ok);
            if (!ok) {
                return 0;
            }
            i += step;
        }
    }
    return 1;
}

size_t pic_utf8_clip(const char *s, size_t n) {
    size_t i = n;
    if (!s || n == 0) {
        return 0;
    }
    while (i > 0 && n - i < 3 && ((unsigned char)s[i - 1] & 0xC0) == 0x80) {
        i--;
    }
    if (i == 0) {
        return n;
    }
    {
        size_t start = i - 1;
        unsigned char b0 = (unsigned char)s[start];
        size_t have = n - start;
        size_t need = (b0 >= 0xC2 && b0 <= 0xDF) ? 2
                    : (b0 >= 0xE0 && b0 <= 0xEF) ? 3
                    : (b0 >= 0xF0 && b0 <= 0xF4) ? 4
                                                 : 0;
        if (need > have) {
            if (have == 1) {
                return start;
            }
            {
                unsigned char b1 = (unsigned char)s[start + 1];
                int ok = 1;
                if (need == 3) {
                    ok = !(b0 == 0xE0 && b1 < 0xA0) && !(b0 == 0xED && b1 >= 0xA0);
                } else if (need == 4) {
                    ok = !(b0 == 0xF0 && b1 < 0x90) && !(b0 == 0xF4 && b1 >= 0x90);
                }
                if (ok) {
                    return start;
                }
            }
        }
    }
    return n;
}

char *pic_utf8_sanitize(const char *s, size_t n, size_t *out_len) {
    size_t i = 0, need = 0, o = 0;
    int all_valid = 1;
    char *out;
    if (n == 0) {
        out = malloc(1);
        if (out) {
            out[0] = '\0';
        }
        if (out_len) {
            *out_len = 0;
        }
        return out;
    }
    if (!s) {
        return NULL;
    }
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        size_t step, add;
        int ok = 0;
        if (c >= 0x01 && c <= 0x7F) {
            step = 1;
            add = 1;
        } else {
            step = pic_utf8_step(s + i, n - i, &ok);
            if (ok) {
                add = step;
            } else {
                all_valid = 0;
                add = 3;
            }
        }
        if (add > SIZE_MAX - 1 - need) {
            return NULL;
        }
        need += add;
        i += step;
    }
    out = malloc(need + 1);
    if (!out) {
        return NULL;
    }
    if (all_valid) {
        memcpy(out, s, n);
        out[n] = '\0';
        if (out_len) {
            *out_len = n;
        }
        return out;
    }
    for (i = 0; i < n;) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 0x01 && c <= 0x7F) {
            out[o++] = (char)c;
            i++;
        } else {
            int ok = 0;
            size_t step = pic_utf8_step(s + i, n - i, &ok);
            if (ok) {
                memcpy(out + o, s + i, step);
                o += step;
            } else {
                memcpy(out + o, "\xEF\xBF\xBD", 3);
                o += 3;
            }
            i += step;
        }
    }
    out[o] = '\0';
    if (out_len) {
        *out_len = o;
    }
    return out;
}
