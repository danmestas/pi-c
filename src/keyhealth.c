/* What a provider's refusal means for the key that sent it, and how pic says
 * so. See keyhealth.h. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "keyhealth.h"

/* ---- the vendors' words (data) ----------------------------------------------
 * A row matches when its status is 0 or the reply's, and its text is "" or
 * appears in the error body or message (any case). The first match wins; a
 * reply no row matches falls to its status: 429 by how long it says to wait,
 * 5xx transient, anything else other. */
typedef struct {
    int status;
    const char *text;
    pic_key_state state;
} kh_row;

static const kh_row kh_rows[] = {
    /* OpenAI: the quota is spent, sent as a 429 that waiting will not cure. */
    {0, "insufficient_quota", PIC_KEY_CREDIT},
    /* OpenAI: prepaid credit spent ("You have no credits remaining"), a 429 too. */
    {0, "credit_balance_exhausted", PIC_KEY_CREDIT},
    /* Anthropic: the spend limit set on the account, a 400 that says when access
     * comes back ("You will regain access on 2026-12-01 at 00:00 UTC"). */
    {0, "specified API usage limits", PIC_KEY_LIMITED},
    /* Anthropic: a billing error, and "Your credit balance is too low", seen as 400 and as 402. */
    {0, "billing_error", PIC_KEY_CREDIT},
    {0, "credit balance is too low", PIC_KEY_CREDIT},
    /* OpenRouter: 402 for spent credit or a key's limit (metadata.limit_source names which). */
    {402, "", PIC_KEY_CREDIT},
    /* The key itself refused. */
    {0, "authentication_error", PIC_KEY_INVALID},
    {0, "invalid_api_key", PIC_KEY_INVALID},
    {401, "", PIC_KEY_INVALID},
    {403, "", PIC_KEY_INVALID},
    /* Anthropic's overload. */
    {529, "", PIC_KEY_TRANSIENT},
    {0, "overloaded_error", PIC_KEY_TRANSIENT},
};

static int kh_has(const char *hay, const char *needle) {
    size_t n = strlen(needle);
    for (; *hay; hay++) {
        if (strncasecmp(hay, needle, n) == 0) {
            return 1;
        }
    }
    return 0;
}

/* "2026-11-18T11:26:40Z" (a fraction allowed, UTC only) as ms, or 0. */
static long long kh_rfc3339(const char *v) {
    struct tm tm;
    int y, mo, d, h, mi, consumed = 0;
    double sec;
    time_t t;
    if (sscanf(v, "%4d-%2d-%2dT%2d:%2d:%lf%n", &y, &mo, &d, &h, &mi, &sec, &consumed) != 6 ||
        (v[consumed] != 'Z' && v[consumed] != 'z')) {
        return 0;
    }
    memset(&tm, 0, sizeof tm);
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_sec = 0;
    t = timegm(&tm);
    return t == (time_t)-1 ? 0 : (long long)t * 1000 + (long long)(sec * 1000.0 + 0.5);
}

/* "regain access on 2026-12-01 at 00:00 UTC" anywhere in TEXT, as ms, or 0. */
static long long kh_regain(const char *text) {
    static const char lead[] = "regain access on ";
    char at[32];
    int y, mo, d, h, mi;
    for (const char *p = text; p && *p; p++) {
        if (strncasecmp(p, lead, sizeof lead - 1) == 0 &&
            sscanf(p + sizeof lead - 1, "%4d-%2d-%2d at %2d:%2d UTC", &y, &mo, &d, &h, &mi) == 5) {
            (void)snprintf(at, sizeof at, "%04d-%02d-%02dT%02d:%02d:00Z", y, mo, d, h, mi);
            return kh_rfc3339(at);
        }
    }
    return 0;
}

/* OpenAI's "6m0s", "1s", "20ms", "1h2m3.5s" as ms, or -1. */
static long long kh_duration(const char *v) {
    double total = 0;
    int any = 0;
    while (*v && *v != '\n') {
        char *end;
        double n = strtod(v, &end);
        if (end == v) {
            return -1;
        }
        v = end;
        if (strncmp(v, "ms", 2) == 0) {
            total += n, v += 2;
        } else if (*v == 'h') {
            total += n * 3600000.0, v++;
        } else if (*v == 'm') {
            total += n * 60000.0, v++;
        } else if (*v == 's') {
            total += n * 1000.0, v++;
        } else {
            return -1;
        }
        any = 1;
    }
    return any ? (long long)(total + 0.5) : -1;
}

#define KH_MAX_SECS 3153600000LL /* 100 years: avoids signed overflow on * 1000LL */
#define KH_MAX_UNIX_SEC 4102444800LL /* 2100-01-01 UTC */

/* Parse a reset timestamp/duration: RFC3339, unix ms (>1e12), unix sec (>1e9), or duration ("6m0s"). 0 when invalid. */
static long long kh_reset_value(const char *v, long long now_ms) {
    char *end = NULL;
    long long n;
    if (!v || !*v) {
        return 0;
    }
    if ((n = kh_rfc3339(v)) > 0) {
        return n;
    }
    if (isdigit((unsigned char)*v)) {
        n = strtoll(v, &end, 10);
        if (end && *end == '\0' && n > 0) {
            if (n > 1000000000000LL && n <= KH_MAX_UNIX_SEC * 1000LL) {
                return n; /* unix ms */
            }
            if (n > 1000000000LL && n <= KH_MAX_UNIX_SEC) {
                return n * 1000LL; /* unix seconds */
            }
            if (n <= KH_MAX_SECS) {
                return now_ms + n * 1000LL; /* relative seconds */
            }
            return 0;
        }
    }
    n = kh_duration(v);
    return n >= 0 ? now_ms + n : 0;
}

/* When the limit lifts, from Retry-After or the rate-limit header lines
 * (the latest reset named), as ms; 0 when nothing says. */
static long long kh_until(const char *ratelimit, const char *retry_after, long long now_ms) {
    long long until = 0;
    if (retry_after && *retry_after) {
        char *end;
        long secs = strtol(retry_after, &end, 10);
        if (*end == '\0' && secs >= 0) {
            return now_ms + secs * 1000LL;
        }
    }
    for (const char *line = ratelimit; line && *line;) {
        const char *nl = strchr(line, '\n');
        size_t n = nl ? (size_t)(nl - line) : strlen(line);
        char one[200], *colon;
        long long at = 0;
        (void)snprintf(one, sizeof one, "%.*s", (int)(n < sizeof one ? n : sizeof one - 1), line);
        if ((colon = strstr(one, ": "))) {
            const char *value = colon + 2;
            size_t kn;
            *colon = '\0';
            kn = strlen(one);
            if (strncmp(one, "anthropic-ratelimit-unified-", 28) == 0 && kn > 6 && strcmp(one + kn - 6, "-reset") == 0) {
                at = kh_reset_value(value, now_ms);
            } else if (strncmp(one, "anthropic-ratelimit-", 20) == 0 && kn > 6 && strcmp(one + kn - 6, "-reset") == 0) {
                at = kh_rfc3339(value);
            } else if (strncmp(one, "x-ratelimit-reset-", 18) == 0) {
                long long ms = kh_duration(value);
                at = ms >= 0 ? now_ms + ms : 0;
            } else if (strcmp(one, "x-ratelimit-reset") == 0) { /* OpenRouter: ms since the epoch */
                at = strtoll(value, NULL, 10);
            } else if (strncmp(one, "x-codex-", 8) == 0 && kn > 9 && strcmp(one + kn - 9, "-reset-at") == 0) {
                at = kh_reset_value(value, now_ms);
            } else if (strncmp(one, "x-codex-", 8) == 0 && kn > 20 && strcmp(one + kn - 20, "-reset-after-seconds") == 0) {
                char *end = NULL;
                long long secs = strtoll(value, &end, 10);
                if (end && *end == '\0' && secs >= 0 && secs <= KH_MAX_SECS) {
                    at = now_ms + secs * 1000LL;
                }
            }
        }
        if (at > until) {
            until = at;
        }
        line = nl ? nl + 1 : NULL;
    }
    return until;
}

void pic_keyhealth_classify(const char *provider, int status, const char *body, const char *message,
                            const char *ratelimit, const char *retry_after, long long now_ms, pic_key_health *h) {
    h->status = status;
    h->checked_ms = now_ms;
    h->until_ms = 0;
    h->has_windows = 0;
    h->windows_json[0] = '\0';
    if (ratelimit && *ratelimit &&
        pic_keyhealth_parse_windows(provider, ratelimit, "header", now_ms, h->windows_json, sizeof h->windows_json) > 0) {
        h->has_windows = 1;
    }
    (void)snprintf(h->reason, sizeof h->reason, "%.160s", message ? message : "");
    for (size_t i = 0; i < sizeof kh_rows / sizeof kh_rows[0]; i++) {
        const kh_row *r = &kh_rows[i];
        if ((r->status == 0 || r->status == status) &&
            (!*r->text || kh_has(body ? body : "", r->text) || kh_has(message ? message : "", r->text))) {
            h->state = r->state;
            if (h->state == PIC_KEY_LIMITED) { /* until the time the words name; none named, waiting will not help */
                long long until = kh_regain(message ? message : "");
                h->until_ms = until ? until : kh_regain(body ? body : "");
                h->state = h->until_ms > now_ms ? PIC_KEY_LIMITED : PIC_KEY_CREDIT;
                h->until_ms = h->state == PIC_KEY_LIMITED ? h->until_ms : 0;
            }
            return;
        }
    }
    if (status == 429) {
        long long until = kh_until(ratelimit, retry_after, now_ms);
        h->state = until - now_ms >= PIC_KEYHEALTH_LONG_MS ? PIC_KEY_LIMITED : PIC_KEY_TRANSIENT;
        h->until_ms = h->state == PIC_KEY_LIMITED ? until : 0;
    } else if (status >= 500) {
        h->state = PIC_KEY_TRANSIENT;
    } else {
        h->state = PIC_KEY_OTHER;
    }
}

/* ---- the words ------------------------------------------------------------- */

static void kh_clock(long long ms, long long now_ms, char *out, size_t cap) {
    time_t t = (time_t)(ms / 1000), now = (time_t)(now_ms / 1000);
    struct tm tm, today;
    (void)localtime_r(&t, &tm);
    (void)localtime_r(&now, &today);
    (void)strftime(out, cap, tm.tm_year == today.tm_year && tm.tm_yday == today.tm_yday ? "%H:%M" : "%Y-%m-%d %H:%M", &tm);
}

void pic_keyhealth_until(long long until_ms, long long now_ms, char *out, size_t cap) {
    char at[32];
    long long mins = (until_ms - now_ms + 59999) / 60000;
    kh_clock(until_ms, now_ms, at, sizeof at);
    if (mins >= 120) {
        (void)snprintf(out, cap, "%s (%lld h)", at, (mins + 30) / 60);
    } else {
        (void)snprintf(out, cap, "%s (%lld min)", at, mins < 1 ? 1 : mins);
    }
}

void pic_keyhealth_message(const char *provider, const char *label, const pic_key_health *h, long long now_ms, char *out,
                           size_t cap) {
    char why[200], until[48];
    (void)snprintf(why, sizeof why, "HTTP %d%s%.160s", h->status, h->reason[0] ? ": " : "", h->reason);
    switch (h->state) {
    case PIC_KEY_CREDIT:
        (void)snprintf(out, cap, "The key \"%s\" for %s is out of credit (%s).", label, provider, why);
        break;
    case PIC_KEY_INVALID:
        (void)snprintf(out, cap, "%s refused the key \"%s\" (%s).", provider, label, why);
        break;
    case PIC_KEY_LIMITED:
        pic_keyhealth_until(h->until_ms, now_ms, until, sizeof until);
        (void)snprintf(out, cap, "The key \"%s\" for %s is limited until %s (%s).", label, provider, until, why);
        break;
    default:
        (void)snprintf(out, cap, "%s", why);
    }
}

void pic_keyhealth_headline(const char *provider, const char *label, const pic_key_health *h, long long now_ms, char *out,
                            size_t cap) {
    char until[48];
    switch (h->state) {
    case PIC_KEY_CREDIT:
        (void)snprintf(out, cap, "The key \"%s\" is out of credit. Nothing was lost.", label);
        break;
    case PIC_KEY_INVALID:
        (void)snprintf(out, cap, "%s refused the key \"%s\" (HTTP %d).", provider, label, h->status);
        break;
    case PIC_KEY_LIMITED:
        pic_keyhealth_until(h->until_ms, now_ms, until, sizeof until);
        (void)snprintf(out, cap, "Limited until %s.", until);
        break;
    default:
        (void)snprintf(out, cap, "The key \"%s\" failed (HTTP %d). Nothing was lost.", label, h->status);
    }
}

const char *pic_keyhealth_offers(pic_key_state state, int have_other) {
    switch (state) {
    case PIC_KEY_INVALID:
        return have_other ? "slm" : "lm";
    case PIC_KEY_LIMITED:
        return have_other ? "wsm" : "wm";
    default:
        return have_other ? "sm" : "m";
    }
}

int pic_keyhealth_bad(const pic_key_health *h, long long now_ms) {
    return h->state == PIC_KEY_INVALID || h->state == PIC_KEY_CREDIT || (h->state == PIC_KEY_LIMITED && h->until_ms > now_ms);
}

/* A failure a free check has said valid since: both facts, "valid · last request failed 03:20
 * (usage limit until Dec 1)". A limit a day or more away is named by its day. */
static void kh_failed_since(const pic_key_health *h, long long now_ms, char *out, size_t cap) {
    static const char *const months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                         "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    char at[32], what[64];
    kh_clock(h->checked_ms, now_ms, at, sizeof at);
    if (h->state == PIC_KEY_LIMITED && h->until_ms > now_ms) {
        if (h->until_ms - now_ms >= 24 * 3600000LL) {
            time_t t = (time_t)(h->until_ms / 1000);
            struct tm tm;
            (void)localtime_r(&t, &tm);
            (void)snprintf(what, sizeof what, "usage limit until %s %d", months[tm.tm_mon], tm.tm_mday);
        } else {
            char until[32];
            kh_clock(h->until_ms, now_ms, until, sizeof until);
            (void)snprintf(what, sizeof what, "limited until %s", until);
        }
    } else {
        (void)snprintf(what, sizeof what, "%s", h->state == PIC_KEY_CREDIT    ? "out of credit"
                                                : h->state == PIC_KEY_INVALID ? "refused"
                                                                              : "limited");
    }
    (void)snprintf(out, cap, "valid \xc2\xb7 last request failed %s (%s)", at, what);
}

void pic_keyhealth_phrase(const pic_key_health *h, long long now_ms, char *out, size_t cap) {
    char at[32];
    long long ago = (now_ms - h->checked_ms) / 60000;
    kh_clock(h->checked_ms, now_ms, at, sizeof at);
    if ((h->state == PIC_KEY_CREDIT || h->state == PIC_KEY_INVALID || h->state == PIC_KEY_LIMITED) &&
        h->valid_ms > h->checked_ms) {
        kh_failed_since(h, now_ms, out, cap);
        return;
    }
    switch (h->state) {
    case PIC_KEY_OK:
        if (h->has_remaining) {
            const char *unit = h->currency[0] ? h->currency : "$";
            (void)snprintf(out, cap, "%s%s%.2f left", unit, isalpha((unsigned char)unit[strlen(unit) - 1]) ? " " : "",
                           h->remaining);
        } else if (ago < 1) {
            (void)snprintf(out, cap, "valid, checked just now");
        } else if (ago < 120) {
            (void)snprintf(out, cap, "valid, checked %lld min ago", ago);
        } else {
            (void)snprintf(out, cap, "valid, checked %s", at);
        }
        break;
    case PIC_KEY_CREDIT: /* a free check's 200 that reports nothing left has no status to show */
    case PIC_KEY_INVALID: {
        char http[24] = "";
        if (h->status && h->status != 200) {
            (void)snprintf(http, sizeof http, " (HTTP %d)", h->status);
        }
        (void)snprintf(out, cap, "%s since %s%s", h->state == PIC_KEY_CREDIT ? "out of credit" : "refused", at, http);
        break;
    }
    case PIC_KEY_LIMITED:
        if (h->until_ms > now_ms) {
            char until[48];
            pic_keyhealth_until(h->until_ms, now_ms, until, sizeof until);
            (void)snprintf(out, cap, "limited until %s", until);
        } else {
            kh_clock(h->until_ms, now_ms, at, sizeof at);
            (void)snprintf(out, cap, "was limited until %s", at);
        }
        break;
    case PIC_KEY_OTHER: /* a free check that learnt nothing */
        if (h->status) {
            (void)snprintf(out, cap, "check failed (HTTP %d)", h->status);
        } else if (h->reason[0]) {
            (void)snprintf(out, cap, "check failed: %.120s", h->reason);
        } else {
            (void)snprintf(out, cap, "not checked yet");
        }
        break;
    default:
        (void)snprintf(out, cap, "not checked yet");
    }
}

void pic_keyhealth_alert(const pic_key_health *h, long long now_ms, char *out, size_t cap) {
    char at[32];
    out[0] = '\0';
    if (h->state == PIC_KEY_CREDIT) {
        (void)snprintf(out, cap, "! out of credit");
    } else if (h->state == PIC_KEY_INVALID) {
        (void)snprintf(out, cap, "! refused");
    } else if (h->state == PIC_KEY_LIMITED && h->until_ms > now_ms) {
        kh_clock(h->until_ms, now_ms, at, sizeof at);
        (void)snprintf(out, cap, "! limited until %s", at);
    }
}

/* ---- quota window parsing and formatting ----------------------------------- */

static int kh_num_double(const char *v, double *out) {
    char *end = NULL;
    double d;
    if (!v || !*v) {
        return 0;
    }
    d = strtod(v, &end);
    if (!end || end == v || *end != '\0' || (d != d) || d < -1e18 || d > 1e18) {
        return 0;
    }
    *out = d;
    return 1;
}

static int kh_num_ll(const char *v, long long *out) {
    char *end = NULL;
    long long n;
    if (!v || !*v || (!isdigit((unsigned char)*v) && *v != '-')) {
        return 0;
    }
    n = strtoll(v, &end, 10);
    if (!end || end == v || *end != '\0') {
        return 0;
    }
    *out = n;
    return 1;
}

static double kh_clamp_pct(double pct) {
    if (pct != pct || pct < 0.0) {
        return 0.0;
    }
    return pct > 100.0 ? 100.0 : pct;
}

static void kh_window_label_mins(long long mins, const char *fallback, char *out, size_t cap) {
    if (mins == 300) {
        (void)snprintf(out, cap, "5h");
    } else if (mins == 10080) {
        (void)snprintf(out, cap, "7d");
    } else if (mins > 0 && mins % 1440 == 0) {
        (void)snprintf(out, cap, "%lldd", mins / 1440);
    } else if (mins > 0 && mins % 60 == 0) {
        (void)snprintf(out, cap, "%lldh", mins / 60);
    } else if (mins > 0) {
        (void)snprintf(out, cap, "%lldm", mins);
    } else {
        (void)snprintf(out, cap, "%s", fallback);
    }
}

/* Safe ASCII token check for JSON strings emitted without escaping. */
static int kh_safe_tok(const char *s) {
    if (!s || !*s) {
        return 0;
    }
    for (; *s; s++) {
        if (!isalnum((unsigned char)*s) && *s != '_' && *s != '-') {
            return 0;
        }
    }
    return 1;
}

int pic_keyhealth_encode_windows(const pic_quota_window *w, int n, char *out_json, size_t cap) {
    size_t used = 0;
    int encoded = 0;
    if (!out_json || cap < 3) {
        return 0;
    }
    out_json[0] = '\0';
    if (!w || n <= 0) {
        return 0;
    }
    if (n > PIC_QUOTA_MAX_WINDOWS) {
        n = PIC_QUOTA_MAX_WINDOWS;
    }
    out_json[used++] = '[';
    out_json[used] = '\0';
    for (int i = 0; i < n; i++) {
        char item[256];
        const char *lab = kh_safe_tok(w[i].label) ? w[i].label : "window";
        const char *unit = kh_safe_tok(w[i].unit) ? w[i].unit : "pct";
        const char *src = kh_safe_tok(w[i].source) ? w[i].source : "header";
        char rem_s[32], lim_s[32], pct_s[32];
        int len;
        if (w[i].used_pct >= 0.0) {
            (void)snprintf(pct_s, sizeof pct_s, "%.1f", kh_clamp_pct(w[i].used_pct));
        } else {
            (void)snprintf(pct_s, sizeof pct_s, "null");
        }
        if (w[i].remaining >= 0) {
            (void)snprintf(rem_s, sizeof rem_s, "%lld", w[i].remaining);
        } else {
            (void)snprintf(rem_s, sizeof rem_s, "null");
        }
        if (w[i].limit > 0) {
            (void)snprintf(lim_s, sizeof lim_s, "%lld", w[i].limit);
        } else {
            (void)snprintf(lim_s, sizeof lim_s, "null");
        }
        len = snprintf(item, sizeof item,
                       "%s{\"label\":\"%s\",\"used_pct\":%s,\"remaining\":%s,\"limit\":%s,"
                       "\"unit\":\"%s\",\"reset_ms\":%lld,\"observed_ms\":%lld,\"source\":\"%s\"}",
                       encoded ? "," : "", lab, pct_s, rem_s, lim_s, unit, w[i].reset_ms > 0 ? w[i].reset_ms : 0LL,
                       w[i].observed_ms > 0 ? w[i].observed_ms : 0LL, src);
        if (len <= 0 || (size_t)len >= sizeof item || used + (size_t)len + 2 > cap) {
            break;
        }
        memcpy(out_json + used, item, (size_t)len);
        used += (size_t)len;
        out_json[used] = '\0';
        encoded++;
    }
    if (encoded == 0) {
        out_json[0] = '\0';
        return 0;
    }
    out_json[used++] = ']';
    out_json[used] = '\0';
    return encoded;
}

typedef struct {
    int has_pct;
    double used_pct;
    long long mins;
    long long reset_ms;
    int rejected;
} kh_pct_acc;

typedef struct {
    int has_lim, has_rem;
    long long limit, remaining;
    long long reset_ms;
} kh_cnt_acc;

static void kh_emit_pct(pic_quota_window *out, int *n, const char *label, const kh_pct_acc *a, long long now_ms,
                        const char *source) {
    pic_quota_window *w;
    if (*n >= PIC_QUOTA_MAX_WINDOWS || (!a->has_pct && !a->rejected)) {
        return;
    }
    w = &out[(*n)++];
    memset(w, 0, sizeof *w);
    (void)snprintf(w->label, sizeof w->label, "%s", label);
    w->used_pct = a->has_pct ? kh_clamp_pct(a->used_pct) : 100.0;
    w->remaining = -1;
    w->limit = -1;
    (void)snprintf(w->unit, sizeof w->unit, "pct");
    w->reset_ms = a->reset_ms;
    w->observed_ms = now_ms;
    (void)snprintf(w->source, sizeof w->source, "%s", source && *source ? source : "header");
}

static void kh_emit_cnt(pic_quota_window *out, int *n, const char *label, const char *unit, const kh_cnt_acc *a,
                        long long now_ms, const char *source) {
    pic_quota_window *w;
    long long rem;
    if (*n >= PIC_QUOTA_MAX_WINDOWS || !a->has_lim || !a->has_rem || a->limit <= 0) {
        return;
    }
    rem = a->remaining < 0 ? 0 : (a->remaining > a->limit ? a->limit : a->remaining);
    w = &out[(*n)++];
    memset(w, 0, sizeof *w);
    (void)snprintf(w->label, sizeof w->label, "%s", label);
    w->limit = a->limit;
    w->remaining = rem;
    w->used_pct = kh_clamp_pct(100.0 * (double)(a->limit - rem) / (double)a->limit);
    (void)snprintf(w->unit, sizeof w->unit, "%s", unit);
    w->reset_ms = a->reset_ms;
    w->observed_ms = now_ms;
    (void)snprintf(w->source, sizeof w->source, "%s", source && *source ? source : "header");
}

int pic_keyhealth_parse_windows(const char *provider, const char *ratelimit, const char *source, long long now_ms,
                                char *out_json, size_t cap) {
    kh_pct_acc cx_pri, cx_sec, u5h, u7d;
    kh_cnt_acc rpm, itpm, otpm, tpm, month;
    pic_quota_window out[PIC_QUOTA_MAX_WINDOWS];
    int n = 0;
    (void)provider;
    if (out_json && cap) {
        out_json[0] = '\0';
    }
    if (!ratelimit || !*ratelimit || !out_json || cap < 3) {
        return 0;
    }
    memset(&cx_pri, 0, sizeof cx_pri);
    memset(&cx_sec, 0, sizeof cx_sec);
    memset(&u5h, 0, sizeof u5h);
    memset(&u7d, 0, sizeof u7d);
    memset(&rpm, 0, sizeof rpm);
    memset(&itpm, 0, sizeof itpm);
    memset(&otpm, 0, sizeof otpm);
    memset(&tpm, 0, sizeof tpm);
    memset(&month, 0, sizeof month);
    for (const char *line = ratelimit; line && *line;) {
        const char *nl = strchr(line, '\n');
        size_t ln = nl ? (size_t)(nl - line) : strlen(line);
        char one[256], *colon;
        (void)snprintf(one, sizeof one, "%.*s", (int)(ln < sizeof one ? ln : sizeof one - 1), line);
        if ((colon = strstr(one, ": "))) {
            const char *val = colon + 2;
            double d = 0.0;
            long long v = 0;
            *colon = '\0';
            /* Codex / ChatGPT OAuth headers */
            if (strcmp(one, "x-codex-primary-used-percent") == 0 && kh_num_double(val, &d) && d >= 0.0 && d <= 100.0) {
                cx_pri.used_pct = d;
                cx_pri.has_pct = 1;
            } else if (strcmp(one, "x-codex-primary-window-minutes") == 0 && kh_num_ll(val, &v) && v > 0) {
                cx_pri.mins = v;
            } else if (strcmp(one, "x-codex-primary-reset-at") == 0) {
                cx_pri.reset_ms = kh_reset_value(val, now_ms);
            } else if (strcmp(one, "x-codex-primary-reset-after-seconds") == 0 && kh_num_ll(val, &v) && v >= 0 &&
                       v <= KH_MAX_SECS && !cx_pri.reset_ms) {
                cx_pri.reset_ms = now_ms + v * 1000LL;
            } else if (strcmp(one, "x-codex-secondary-used-percent") == 0 && kh_num_double(val, &d) && d >= 0.0 && d <= 100.0) {
                cx_sec.used_pct = d;
                cx_sec.has_pct = 1;
            } else if (strcmp(one, "x-codex-secondary-window-minutes") == 0 && kh_num_ll(val, &v) && v > 0) {
                cx_sec.mins = v;
            } else if (strcmp(one, "x-codex-secondary-reset-at") == 0) {
                cx_sec.reset_ms = kh_reset_value(val, now_ms);
            } else if (strcmp(one, "x-codex-secondary-reset-after-seconds") == 0 && kh_num_ll(val, &v) && v >= 0 &&
                       v <= KH_MAX_SECS && !cx_sec.reset_ms) {
                cx_sec.reset_ms = now_ms + v * 1000LL;
            /* Anthropic unified 5h / 7d headers */
            } else if (strcmp(one, "anthropic-ratelimit-unified-5h-utilization") == 0 && kh_num_double(val, &d) && d >= 0.0) {
                u5h.used_pct = d <= 1.0 ? d * 100.0 : d;
                u5h.has_pct = 1;
            } else if (strcmp(one, "anthropic-ratelimit-unified-5h-reset") == 0) {
                u5h.reset_ms = kh_reset_value(val, now_ms);
            } else if (strcmp(one, "anthropic-ratelimit-unified-5h-status") == 0 && strcasecmp(val, "rejected") == 0) {
                u5h.rejected = 1;
            } else if (strcmp(one, "anthropic-ratelimit-unified-7d-utilization") == 0 && kh_num_double(val, &d) && d >= 0.0) {
                u7d.used_pct = d <= 1.0 ? d * 100.0 : d;
                u7d.has_pct = 1;
            } else if (strcmp(one, "anthropic-ratelimit-unified-7d-reset") == 0) {
                u7d.reset_ms = kh_reset_value(val, now_ms);
            } else if (strcmp(one, "anthropic-ratelimit-unified-7d-status") == 0 && strcasecmp(val, "rejected") == 0) {
                u7d.rejected = 1;
            /* Anthropic standard API key headers */
            } else if (strcmp(one, "anthropic-ratelimit-requests-limit") == 0 && kh_num_ll(val, &v) && v > 0) {
                rpm.limit = v;
                rpm.has_lim = 1;
            } else if (strcmp(one, "anthropic-ratelimit-requests-remaining") == 0 && kh_num_ll(val, &v) && v >= 0) {
                rpm.remaining = v;
                rpm.has_rem = 1;
            } else if (strcmp(one, "anthropic-ratelimit-requests-reset") == 0) {
                rpm.reset_ms = kh_reset_value(val, now_ms);
            } else if (strcmp(one, "anthropic-ratelimit-input-tokens-limit") == 0 && kh_num_ll(val, &v) && v > 0) {
                itpm.limit = v;
                itpm.has_lim = 1;
            } else if (strcmp(one, "anthropic-ratelimit-input-tokens-remaining") == 0 && kh_num_ll(val, &v) && v >= 0) {
                itpm.remaining = v;
                itpm.has_rem = 1;
            } else if (strcmp(one, "anthropic-ratelimit-input-tokens-reset") == 0) {
                itpm.reset_ms = kh_reset_value(val, now_ms);
            } else if (strcmp(one, "anthropic-ratelimit-output-tokens-limit") == 0 && kh_num_ll(val, &v) && v > 0) {
                otpm.limit = v;
                otpm.has_lim = 1;
            } else if (strcmp(one, "anthropic-ratelimit-output-tokens-remaining") == 0 && kh_num_ll(val, &v) && v >= 0) {
                otpm.remaining = v;
                otpm.has_rem = 1;
            } else if (strcmp(one, "anthropic-ratelimit-output-tokens-reset") == 0) {
                otpm.reset_ms = kh_reset_value(val, now_ms);
            } else if (strcmp(one, "anthropic-ratelimit-tokens-limit") == 0 && kh_num_ll(val, &v) && v > 0) {
                tpm.limit = v;
                tpm.has_lim = 1;
            } else if (strcmp(one, "anthropic-ratelimit-tokens-remaining") == 0 && kh_num_ll(val, &v) && v >= 0) {
                tpm.remaining = v;
                tpm.has_rem = 1;
            } else if (strcmp(one, "anthropic-ratelimit-tokens-reset") == 0) {
                tpm.reset_ms = kh_reset_value(val, now_ms);
            /* OpenAI / xAI / Groq / Together / Mistral standard x-ratelimit-* headers */
            } else if (strcmp(one, "x-ratelimit-limit-requests") == 0 && kh_num_ll(val, &v) && v > 0) {
                rpm.limit = v;
                rpm.has_lim = 1;
            } else if (strcmp(one, "x-ratelimit-remaining-requests") == 0 && kh_num_ll(val, &v) && v >= 0) {
                rpm.remaining = v;
                rpm.has_rem = 1;
            } else if (strcmp(one, "x-ratelimit-reset-requests") == 0) {
                rpm.reset_ms = kh_reset_value(val, now_ms);
            } else if ((strcmp(one, "x-ratelimit-limit-tokens") == 0 || strcmp(one, "x-ratelimit-limit-tokens-minute") == 0) &&
                       kh_num_ll(val, &v) && v > 0) {
                tpm.limit = v;
                tpm.has_lim = 1;
            } else if ((strcmp(one, "x-ratelimit-remaining-tokens") == 0 ||
                        strcmp(one, "x-ratelimit-remaining-tokens-minute") == 0) &&
                       kh_num_ll(val, &v) && v >= 0) {
                tpm.remaining = v;
                tpm.has_rem = 1;
            } else if (strcmp(one, "x-ratelimit-reset-tokens") == 0 || strcmp(one, "x-ratelimit-reset-tokens-minute") == 0) {
                tpm.reset_ms = kh_reset_value(val, now_ms);
            } else if (strcmp(one, "x-ratelimit-limit-tokens-month") == 0 && kh_num_ll(val, &v) && v > 0) {
                month.limit = v;
                month.has_lim = 1;
            } else if (strcmp(one, "x-ratelimit-remaining-tokens-month") == 0 && kh_num_ll(val, &v) && v >= 0) {
                month.remaining = v;
                month.has_rem = 1;
            } else if (strcmp(one, "x-ratelimit-reset-tokens-month") == 0) {
                month.reset_ms = kh_reset_value(val, now_ms);
            }
        }
        line = nl ? nl + 1 : NULL;
    }
    if (cx_pri.has_pct) {
        char lab[24];
        kh_window_label_mins(cx_pri.mins, "5h", lab, sizeof lab);
        kh_emit_pct(out, &n, lab, &cx_pri, now_ms, source);
    }
    if (cx_sec.has_pct) {
        char lab[24];
        kh_window_label_mins(cx_sec.mins, "7d", lab, sizeof lab);
        kh_emit_pct(out, &n, lab, &cx_sec, now_ms, source);
    }
    kh_emit_pct(out, &n, "5h", &u5h, now_ms, source);
    kh_emit_pct(out, &n, "7d", &u7d, now_ms, source);
    kh_emit_cnt(out, &n, "month", "tokens", &month, now_ms, source);
    kh_emit_cnt(out, &n, "rpm", "requests", &rpm, now_ms, source);
    kh_emit_cnt(out, &n, "itpm", "tokens", &itpm, now_ms, source);
    kh_emit_cnt(out, &n, "otpm", "tokens", &otpm, now_ms, source);
    if (!itpm.has_lim || !otpm.has_lim) {
        kh_emit_cnt(out, &n, "tpm", "tokens", &tpm, now_ms, source);
    }
    return pic_keyhealth_encode_windows(out, n, out_json, cap);
}

void pic_keyhealth_meter(double rem_pct, int width, char *out, size_t cap) {
    int fill, i;
    size_t used = 0;
    if (!out || !cap) {
        return;
    }
    out[0] = '\0';
    if (width <= 0) {
        width = 8;
    }
    if (width > 16) {
        width = 16;
    }
    rem_pct = kh_clamp_pct(rem_pct);
    fill = (int)((rem_pct * (double)width) / 100.0 + 0.5);
    if (fill < 0) {
        fill = 0;
    }
    if (fill > width) {
        fill = width;
    }
    for (i = 0; i < width && used + 4 <= cap; i++) {
        const char *blk = i < fill ? "\xe2\x96\x88" : "\xe2\x96\x91"; /* █ or ░ */
        memcpy(out + used, blk, 3);
        used += 3;
    }
    out[used] = '\0';
}

static void kh_appendf(char *out, size_t cap, size_t *used, const char *fmt, ...) {
    va_list ap;
    int n;
    if (!out || !cap || *used + 1 >= cap) {
        return;
    }
    va_start(ap, fmt);
    n = vsnprintf(out + *used, cap - *used, fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t avail = cap - 1 - *used;
        *used += (size_t)n < avail ? (size_t)n : avail;
    }
}

void pic_keyhealth_reset_str(long long reset_ms, long long now_ms, char *out, size_t cap) {
    static const char *const days[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *const months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                         "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    time_t t, now;
    struct tm tm, today;
    long long diff;
    if (!out || !cap) {
        return;
    }
    if (reset_ms <= 0) {
        out[0] = '\0';
        return;
    }
    diff = reset_ms - now_ms;
    if (diff <= 0) {
        (void)snprintf(out, cap, "reset");
        return;
    }
    t = (time_t)(reset_ms / 1000);
    now = (time_t)(now_ms / 1000);
    if (!localtime_r(&t, &tm) || !localtime_r(&now, &today)) {
        out[0] = '\0';
        return;
    }
    if (tm.tm_year == today.tm_year && tm.tm_yday == today.tm_yday) {
        (void)snprintf(out, cap, "%02d:%02d", tm.tm_hour, tm.tm_min);
    } else if (diff < 7LL * 86400000LL) {
        int wd = tm.tm_wday >= 0 && tm.tm_wday < 7 ? tm.tm_wday : 0;
        (void)snprintf(out, cap, "%s %02d:%02d", days[wd], tm.tm_hour, tm.tm_min);
    } else {
        int mo = tm.tm_mon >= 0 && tm.tm_mon < 12 ? tm.tm_mon : 0;
        (void)snprintf(out, cap, "%d %s", tm.tm_mday, months[mo]);
    }
}

void pic_keyhealth_age_str(long long at_ms, long long now_ms, char *out, size_t cap) {
    long long sec;
    if (!out || !cap) {
        return;
    }
    if (at_ms <= 0) {
        out[0] = '\0';
        return;
    }
    sec = (now_ms - at_ms) / 1000;
    if (sec < 60) {
        (void)snprintf(out, cap, "just now");
    } else if (sec < 3600) {
        (void)snprintf(out, cap, "%lldm ago", sec / 60);
    } else if (sec < 86400) {
        (void)snprintf(out, cap, "%lldh ago", sec / 3600);
    } else {
        (void)snprintf(out, cap, "%lldd ago", sec / 86400);
    }
}

void pic_keyhealth_count_str(long long n, char *out, size_t cap) {
    if (!out || !cap) {
        return;
    }
    if (n >= 1000000LL) {
        (void)snprintf(out, cap, "%.1fM", (double)n / 1000000.0);
    } else if (n >= 10000LL) {
        (void)snprintf(out, cap, "%lldk", (n + 500LL) / 1000LL);
    } else if (n >= 1000LL) {
        (void)snprintf(out, cap, "%.1fk", (double)n / 1000.0);
    } else {
        (void)snprintf(out, cap, "%lld", n);
    }
}

static int kh_is_pct_window(const pic_quota_window *w) {
    return strcmp(w->unit, "pct") == 0 || w->limit <= 0;
}

void pic_keyhealth_windows_inline(const pic_quota_window *w, int n, long long now_ms, int *exhausted, char *out,
                                  size_t cap) {
    size_t used = 0;
    int shown = 0, any_pct = 0;
    if (exhausted) {
        *exhausted = 0;
    }
    if (!out || !cap) {
        return;
    }
    out[0] = '\0';
    for (int i = 0; i < n; i++) {
        if (kh_is_pct_window(&w[i])) {
            any_pct = 1;
            break;
        }
    }
    for (int i = 0; i < n && shown < 2; i++) {
        int expired = w[i].reset_ms > 0 && w[i].reset_ms <= now_ms;
        if (any_pct && !kh_is_pct_window(&w[i])) {
            continue;
        }
        if (kh_is_pct_window(&w[i])) {
            double rem = expired ? 100.0 : kh_clamp_pct(100.0 - w[i].used_pct);
            char bar[64];
            if (!expired && w[i].used_pct >= 100.0 && exhausted) {
                *exhausted = 1;
            }
            pic_keyhealth_meter(rem, 6, bar, sizeof bar);
            kh_appendf(out, cap, &used, "%s%s %s %.0f%%%s", shown ? " \xc2\xb7 " : "", w[i].label, bar, rem,
                       expired ? " (reset)" : "");
            shown++;
        } else if (!expired) {
            char rs[24], ls[24];
            pic_keyhealth_count_str(w[i].remaining, rs, sizeof rs);
            pic_keyhealth_count_str(w[i].limit, ls, sizeof ls);
            kh_appendf(out, cap, &used, "%s%s/%s %s", shown ? " \xc2\xb7 " : "", rs, ls, w[i].label);
            shown++;
        }
    }
}

void pic_keyhealth_windows_cli(const pic_quota_window *w, int n, long long now_ms, char *out, size_t cap) {
    size_t used = 0;
    int shown = 0;
    if (!out || !cap) {
        return;
    }
    out[0] = '\0';
    for (int i = 0; i < n && shown < 3; i++) {
        int expired = w[i].reset_ms > 0 && w[i].reset_ms <= now_ms;
        char rst[32] = "";
        if (kh_is_pct_window(&w[i])) {
            double rem = expired ? 100.0 : kh_clamp_pct(100.0 - w[i].used_pct);
            if (!expired && w[i].reset_ms > 0) {
                pic_keyhealth_reset_str(w[i].reset_ms, now_ms, rst, sizeof rst);
            }
            kh_appendf(out, cap, &used, "%s%s %.0f%%%s%s%s", shown ? " \xc2\xb7 " : "", w[i].label, rem, rst[0] ? " (" : "",
                       expired ? " (reset)" : rst, rst[0] ? ")" : "");
            shown++;
        } else if (!expired) {
            char rs[24], ls[24];
            pic_keyhealth_count_str(w[i].remaining, rs, sizeof rs);
            pic_keyhealth_count_str(w[i].limit, ls, sizeof ls);
            kh_appendf(out, cap, &used, "%s%s/%s %s", shown ? " \xc2\xb7 " : "", rs, ls, w[i].label);
            shown++;
        }
    }
}

void pic_keyhealth_windows_detail(const pic_quota_window *w, int n, long long now_ms, char *out, size_t cap) {
    size_t used = 0;
    int shown = 0;
    if (!out || !cap) {
        return;
    }
    out[0] = '\0';
    for (int i = 0; i < n && shown < 4; i++) {
        int expired = w[i].reset_ms > 0 && w[i].reset_ms <= now_ms;
        char rst[32] = "";
        if (w[i].reset_ms > 0) {
            pic_keyhealth_reset_str(w[i].reset_ms, now_ms, rst, sizeof rst);
        }
        if (kh_is_pct_window(&w[i])) {
            double rem = expired ? 100.0 : kh_clamp_pct(100.0 - w[i].used_pct);
            if (expired) {
                kh_appendf(out, cap, &used, "%s%s: reset", shown ? " \xc2\xb7 " : "", w[i].label);
            } else if (rst[0]) {
                long long mins = (w[i].reset_ms - now_ms + 59999) / 60000;
                char rel[32] = "";
                if (mins >= 60 && mins < 1440) {
                    (void)snprintf(rel, sizeof rel, ", %lldh %lldm", mins / 60, mins % 60);
                } else if (mins > 0 && mins < 60) {
                    (void)snprintf(rel, sizeof rel, ", %lldm", mins);
                }
                kh_appendf(out, cap, &used, "%s%s: %.0f%% left (resets %s%s)", shown ? " \xc2\xb7 " : "", w[i].label, rem,
                           rst, rel);
            } else {
                kh_appendf(out, cap, &used, "%s%s: %.0f%% left", shown ? " \xc2\xb7 " : "", w[i].label, rem);
            }
            shown++;
        } else {
            char rs[24], ls[24];
            pic_keyhealth_count_str(w[i].remaining, rs, sizeof rs);
            pic_keyhealth_count_str(w[i].limit, ls, sizeof ls);
            if (expired) {
                kh_appendf(out, cap, &used, "%s%s: reset", shown ? " \xc2\xb7 " : "", w[i].label);
            } else if (rst[0]) {
                kh_appendf(out, cap, &used, "%s%s: %s/%s (resets %s)", shown ? " \xc2\xb7 " : "", w[i].label, rs, ls, rst);
            } else {
                kh_appendf(out, cap, &used, "%s%s: %s/%s", shown ? " \xc2\xb7 " : "", w[i].label, rs, ls);
            }
            shown++;
        }
    }
}

const pic_cred_health_ops pic_keyhealth_ops = {
    pic_keyhealth_classify,       pic_keyhealth_message,        pic_keyhealth_headline,
    pic_keyhealth_offers,         pic_keyhealth_phrase,         pic_keyhealth_alert,
    pic_keyhealth_bad,            pic_keyhealth_until,          pic_keyhealth_parse_windows,
    pic_keyhealth_windows_inline, pic_keyhealth_windows_cli,    pic_keyhealth_windows_detail,
    pic_keyhealth_meter,          pic_keyhealth_age_str};
