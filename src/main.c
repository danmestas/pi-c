/* pic command line: ask for work, run it durably, inspect the journal. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "acp.h"
#include "acp_serve.h"
#include "acp_stdio.h"
#include "anthropic.h"
#include "ask.h"
#include "attach.h"
#include "commands.h"
#include "gemini.h"
#include "openai_chat.h"
#include "openai_responses.h"
#include "compact.h"
#include "cred.h"
#include "endpoints.h"
#include "mcp.h"
#include "mcp_serve.h"
#include "mcp_stdio.h"
#include "models.h"
#include "keyhealth.h"
#include "keyprobe.h"
#include "help.h"
#include "hooks.h"
#include "image_codec.h"
#include "inbox.h"
#include "peer.h"
#include "perm.h"
#include "toolsearch.h"
#include "listings.h"
#include "input.h"
#include "net.h"
#include "oauth.h"
#include "catalog.h"
#include "userdb.h"
#include "verify.h"
#include "pic.h"
#include "procs.h"
#include "provider_http.h"
#include "prompts.h"
#include "rewind.h"
#include "rpc.h"
#include "search.h"
#include "subagent.h"
#include "webfetch.h"
#include "alpha.h"
#include "rosetta.h"
#include "websearch.h"
#include "settings.h"
#include "share.h"
#include "skills.h"
#include "platform.h"
#include "tui/remote.h"
#include "remote.h"
#include "doctor.h"
#include "update.h"
#include "folder.h"
#include "toolreg.h"
#include "wake.h"
#include "monitor.h"
#include "goal.h"
#include "codemode.h"
#include "tui/tui.h"

/* --context-window: replaces the model's window for automatic compaction (-1: keep). */
static long context_window = -1;
/* --thinking: the thinking level asked for on the command line (NULL: the settings). */
static const char *thinking_opt;
/* --json: Pi-style events on stdout; --stream: stream reply text even when
 * stdout is not a terminal. */
static int json_events, force_stream;
/* --commands: Pi's RPC command lines on stdin steer ask and run (with --json). */
static int main_commands;
/* --hold-key-failures: a reply refused for its key leaves its request
 * unfinished (the terminal's swap prompt); --key LABEL: the model's provider
 * uses its key LABEL for this run; --name / -n: initial session display name. */
static int hold_key_failures_opt;
static const char *key_opt;
static const char *name_opt;
static char name_opt_buf[256];
/* The line mode: ask prints the conversation it joined only when it changes. */
static int quiet;
static char last_session[64]; /* the line mode's conversation, set by ask */
static pic_events events;
/* --mode rpc (rpc.c): a new conversation's id, chosen before its first
 * prompt, and what runs once ask has admitted a prompt. */
static const char *ask_new_id;
static void (*ask_admitted)(void *ctx);
static void *ask_admitted_ctx;
/* The command hooks (hooks.h), loaded once the workspace and journal are known. */
static pic_hooks *hooks;
static char *verify_command; /* the trusted workspace's verify command (verify.h), or NULL */
/* PIC_HOOK_OWNER, taken from the environment so tools and hooks never see it. */
static char main_hook_owner[96];

/* For benchmarks: the trial arm and request cap kept on each request this
 * process admits, and lapse compaction (--trial, --max-requests, --lapse,
 * --lapse-seconds, --lapse-floor; else PIC_TRIAL, PIC_MAX_REQUESTS,
 * PIC_LAPSE, PIC_LAPSE_SECONDS, PIC_LAPSE_FLOOR; else the settings
 * lapseCompaction, lapseSeconds, lapseFloorTokens), handed to the context
 * policy (compact.c), which owns them. Lapse compaction is on by default
 * above 100000 tokens; PIC_LAPSE_HOLDOUT, lapseHoldout and lapseMode are
 * only checked here (compact.c reads them). */
static const char *trial_opt, *max_requests_opt, *lapse_opt, *lapse_seconds_opt, *lapse_floor_opt;
/* --permission-mode, which becomes the conversation's at its next request, and the setting
 * permissionMode, a new conversation's (perm.h): checked at startup, handed to the store. */
static const char *permission_opt, *permission_setting;
static struct {
    const char *trial;
    long max_requests, lapse_seconds, lapse_floor;
    int lapse;
} bench = {NULL, 0, -1, PIC_LAPSE_FLOOR, 1};

static int valid_session_id(const char *id);

/* Opens the journal with the hooks and the context policy attached. */
static int open_store(pic_store *s, const char *db) {
    int rc = pic_open(s, db);
    s->hooks = hooks;
    s->verify = verify_command;
    s->trial = bench.trial;
    s->max_requests = bench.max_requests;
    s->policy = &pic_compact_policy;
    s->stop_policy = &pic_goal_policy; /* whether a goal is met when a request ends (goal.c) */
    s->hold_key_failures = hold_key_failures_opt;
    s->permission_set = permission_opt;
    s->permission_default = permission_setting;
    {
        char *sm = pic_settings_get("steeringMode"), *fm = pic_settings_get("followUpMode");
        s->steer_all = sm && strcmp(sm, "all") == 0;
        s->follow_up_all = fm && strcmp(fm, "all") == 0;
        free(sm);
        free(fm);
    }
    pic_lapse_configure(bench.lapse, bench.lapse_seconds, bench.lapse_floor);
    return rc;
}

/* The flag, else the environment variable, else the setting (*owned is the
 * malloc'd setting, for the caller to free), else NULL. */
static const char *bench_value(const char *flag, const char *env, const char *key, char **owned) {
    const char *e = getenv(env);
    *owned = NULL;
    if (flag) {
        return flag;
    }
    if (e && *e) {
        return e;
    }
    return key ? (*owned = pic_setting(key)) : NULL;
}

/* A whole number from MIN up, or -1. */
static long whole(const char *v, long min) {
    char *end = NULL;
    long n;
    errno = 0;
    n = v && *v ? strtol(v, &end, 10) : -1;
    return errno || !end || *end || n < min ? -1 : n;
}

/* Resolves the benchmark options; -1 with a message for a bad value. */
static int bench_options(void) {
    char *owned;
    const char *v;
    if (pic_userdb(NULL, 0) && (permission_setting = pic_setting("permissionMode")) && !pic_perm_valid(permission_setting)) {
        fprintf(stderr, "pic: the setting permissionMode is %s, not %s\n", PIC_PERM_MODES, permission_setting);
        return -1;
    }
    v = bench_value(trial_opt, "PIC_TRIAL", NULL, &owned);
    if (v) {
        size_t n = strlen(v);
        for (size_t k = 0; k < n; k++) {
            if (v[k] < 0x20 || v[k] > 0x7e) {
                n = 0;
            }
        }
        if (n == 0 || n > 64) {
            fputs("pic: a trial label is 1 to 64 printable characters (--trial, PIC_TRIAL)\n", stderr);
            return -1;
        }
        bench.trial = v;
    }
    if ((v = bench_value(max_requests_opt, "PIC_MAX_REQUESTS", NULL, &owned)) &&
        (bench.max_requests = whole(v, 1)) < 0) {
        fprintf(stderr, "pic: --max-requests takes a number of requests from 1 up, not %s\n", v);
        return -1;
    }
    v = bench_value(lapse_opt, "PIC_LAPSE", "lapseCompaction", &owned);
    if (v && strcmp(v, "on") != 0 && strcmp(v, "off") != 0) {
        fprintf(stderr, "pic: lapse compaction is on or off, not %s (--lapse, PIC_LAPSE, lapseCompaction)\n", v);
        free(owned);
        return -1;
    }
    bench.lapse = !v || strcmp(v, "on") == 0;
    free(owned);
    v = bench_value(lapse_seconds_opt, "PIC_LAPSE_SECONDS", "lapseSeconds", &owned);
    if (v && (bench.lapse_seconds = whole(v, 1)) < 0) {
        fprintf(stderr, "pic: the lapse lifetime is seconds from 1 up, not %s (--lapse-seconds, PIC_LAPSE_SECONDS, lapseSeconds)\n", v);
        free(owned);
        return -1;
    }
    free(owned);
    v = bench_value(lapse_floor_opt, "PIC_LAPSE_FLOOR", "lapseFloorTokens", &owned);
    if (v && (bench.lapse_floor = whole(v, 0)) < 0) {
        fprintf(stderr, "pic: the lapse floor is tokens from 0 up, not %s (--lapse-floor, PIC_LAPSE_FLOOR, lapseFloorTokens)\n", v);
        free(owned);
        return -1;
    }
    free(owned);
    v = bench_value(NULL, "PIC_LAPSE_HOLDOUT", "lapseHoldout", &owned); /* compact.c reads it at each lapse */
    if (v) {
        char *end = NULL;
        double h = strtod(v, &end);
        if (!*v || !end || *end || !(h >= 0.0 && h <= 1.0)) {
            fprintf(stderr, "pic: the lapse holdout is a share from 0 to 1, not %s (PIC_LAPSE_HOLDOUT, lapseHoldout)\n", v);
            free(owned);
            return -1;
        }
    }
    free(owned);
    v = bench_value(NULL, "", "lapseMode", &owned);
    if (v && strcmp(v, "trim") != 0 && strcmp(v, "summary") != 0) {
        fprintf(stderr, "pic: lapseMode is trim or summary, not %s\n", v);
        free(owned);
        return -1;
    }
    free(owned);
    return 0;
}

/* Ctrl-C: the first cancels the running request (pic_run settles it in the
 * journal), a second exits at once and the journal recovers on the next run. */
static void on_interrupt(int sig) {
    if (pic_interrupted == 1) { /* 2 is an abort command's: this is still the first Ctrl-C */
        (void)signal(sig, SIG_DFL);
        (void)raise(sig);
    }
    pic_interrupted = 1;
    pic_interrupt_notify();
}

static void catch_interrupt(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_interrupt; /* no SA_RESTART: blocked waits return */
    sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGINT, &sa, NULL);
}

/* catch_interrupt, and SIGTERM the same way: a standalone request that is stopped while its hooks
 * run (before it is admitted) still ends its conversation. */
static void catch_interrupt_and_term(void) {
    struct sigaction sa;
    catch_interrupt();
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_interrupt;
    sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGTERM, &sa, NULL);
}

/* ---- models and settings ------------------------------------------------ */

static int usage(void);

static int is_help_flag(const char *s) {
    return s && (strcmp(s, "--help") == 0 || strcmp(s, "-h") == 0);
}

/* A setting (malloc'd), or NULL: picu_setting in ~/.pic/pic.sqlite. */
static char *setting(const char *key) { return pic_setting(key); }

/* Sets KEY to VALUE in picu_setting. */
static int set_setting(const char *key, const char *value) { return pic_setting_set(key, value); }

static int print_project(void *ctx, const pic_project *p) {
    (void)ctx;
    printf("%s\t%s\t%s\t%s\n", p->name, p->kind, p->state, p->remote);
    return 0;
}

static int print_setting(void *ctx, const char *key, const char *value) {
    (void)ctx;
    printf("%s=%s\n", key, value);
    return 0;
}

static void level_names(char *out, size_t cap, const char *const *names, int n) {
    size_t used = 0;
    out[0] = '\0';
    for (int i = 0; i < n && used < cap; i++) {
        used += (size_t)snprintf(out + used, cap - used, "%s%s", i ? ", " : "", names[i]);
    }
}

typedef struct {
    sqlite3_stmt *q;
    int json, all, available;
    const char *filter;             /* --list-models FILTER: substring or glob; NULL: all */
    const char *provider_filter;    /* --provider NAME with --list-models; NULL: all */
    char provider[64], key[16];
    char label[PIC_CRED_LABEL_CAP]; /* the provider's key, with no rule */
    pic_cred_rule *rules;           /* keyFor:PATTERN */
    int nrules;
} main_listing;

/* Case-insensitive glob (* and ?) match. */
static int main_glob_match(const char *pat, const char *cand) {
    const char *star = NULL, *ss = NULL;
    while (*cand) {
        if (*pat == '*') {
            star = ++pat;
            ss = cand;
        } else if (*pat == '?' || tolower((unsigned char)*pat) == tolower((unsigned char)*cand)) {
            pat++;
            cand++;
        } else if (star) {
            pat = star;
            cand = ++ss;
        } else {
            return 0;
        }
    }
    while (*pat == '*') {
        pat++;
    }
    return *pat == '\0';
}

/* Case-insensitive substring search. */
static int main_contains_ci(const char *hay, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0) {
        return 1;
    }
    for (; *hay; hay++) {
        size_t k = 0;
        while (k < nlen && hay[k] && tolower((unsigned char)hay[k]) == tolower((unsigned char)needle[k])) {
            k++;
        }
        if (k == nlen) {
            return 1;
        }
    }
    return 0;
}

static int main_model_matches(const char *filter, const char *full, const char *id, const char *name) {
    if (!filter || !*filter) {
        return 1;
    }
    if (strpbrk(filter, "*?")) {
        return main_glob_match(filter, full) || (!strchr(filter, '/') && main_glob_match(filter, id));
    }
    return main_contains_ci(full, filter) || (name && *name && main_contains_ci(name, filter));
}

/* How PROVIDER's key stands, as a request would use it: KEY_WORKS when its
 * last reply came back, KEY_UNTRIED when nothing is known, KEY_FAILED when it
 * was refused, is out of credit or limited, KEY_NONE when it has none. HOW
 * says where the key comes from ("OPENROUTER_API_KEY is set"); WHAT, for a
 * failed one, how ("was refused"); SIGNED_IN, whether it is a subscription's
 * sign-in rather than a key. */
enum { KEY_NONE, KEY_FAILED, KEY_UNTRIED, KEY_WORKS };

typedef struct {
    char name[PIC_CRED_NAME_CAP], env[128], kind[16];
    int found;
} active_cred;

static int note_active(void *ctx, const pic_cred_entry *e) {
    active_cred *c = ctx;
    if (!e->active) {
        return 0;
    }
    (void)snprintf(c->name, sizeof c->name, "%s", e->name ? e->name : "");
    (void)snprintf(c->env, sizeof c->env, "%s", e->env ? e->env : "");
    (void)snprintf(c->kind, sizeof c->kind, "%s", e->kind ? e->kind : "");
    c->found = 1;
    return 1;
}

static int key_standing(const char *provider, char *how, size_t howcap, char *what, size_t whatcap, int *signed_in) {
    char name[128], err[256];
    pic_model m;
    active_cred c;
    pic_key_health h;
    if (how && howcap) {
        how[0] = '\0';
    }
    if (what && whatcap) {
        what[0] = '\0';
    }
    if (signed_in) {
        *signed_in = 0;
    }
    (void)snprintf(name, sizeof name, "%s/x", provider);
    if (pic_model_resolve(name, &m, err, sizeof err) != 0 || !pic_model_available(provider)) {
        return KEY_NONE;
    }
    if (!m.key_env[0] && !m.key_literal[0]) {
        if (how && howcap) {
            (void)snprintf(how, howcap, "%s needs no key", provider);
        }
        return KEY_UNTRIED;
    }
    memset(&c, 0, sizeof c);
    (void)pic_cred_entries(provider, m.key_env, m.key_literal, note_active, &c);
    if (!c.found) {
        return KEY_UNTRIED;
    }
    if (how && howcap) {
        if (strcmp(c.kind, "env") == 0) {
            (void)snprintf(how, howcap, "%s is set", c.env);
        } else if (strcmp(c.kind, "file") == 0) {
            (void)snprintf(how, howcap, "the models file has a key for %s", provider);
        } else if (strcmp(c.kind, "oauth") == 0) {
            (void)snprintf(how, howcap, "you are signed in to %s", provider);
        } else {
            (void)snprintf(how, howcap, "a key for %s is stored", provider);
        }
    }
    if (signed_in) {
        *signed_in = strcmp(c.kind, "oauth") == 0;
    }
    if (pic_cred_health_of(c.name, &h) != 1) {
        return KEY_UNTRIED;
    }
    if (pic_cred_key_bad(&h, pic_platform_get()->wall_ns() / 1000000)) {
        if (what && whatcap) {
            (void)snprintf(what, whatcap, "%s", h.state == PIC_KEY_INVALID  ? "was refused"
                                                : h.state == PIC_KEY_CREDIT ? "is out of credit"
                                                                            : "is rate-limited");
        }
        return KEY_FAILED;
    }
    return h.state == PIC_KEY_OK ? KEY_WORKS : KEY_UNTRIED;
}

static int list_model(void *ctx, const char *provider, const char *json) {
    main_listing *l = ctx;
    char levels[96];
    if (l->provider_filter && strcmp(provider, l->provider_filter) != 0) {
        return 0;
    }
    if (strcmp(provider, l->provider) != 0) {
        char what[64];
        int signed_in, standing;
        (void)snprintf(l->provider, sizeof l->provider, "%s", provider);
        l->label[0] = '\0';
        l->available = pic_model_available(provider);
        standing = key_standing(provider, NULL, 0, what, sizeof what, &signed_in);
        (void)snprintf(l->key, sizeof l->key, "%s",
                       standing == KEY_NONE                                ? "none"
                       : standing == KEY_FAILED                            ? (strstr(what, "refused") ? "refused"
                                                                              : strstr(what, "credit") ? "no credit"
                                                                                                       : "limited")
                       : signed_in && (strcmp(provider, "openai") == 0 ||
                                       strcmp(provider, "openai-codex") == 0) ? "ChatGPT plan"
                       : signed_in                                         ? "signed in"
                       : standing == KEY_WORKS                             ? "ok"
                                                                           : "unknown");
    }
    if (!l->all && !l->available) {
        return 0;
    }
    if (strcmp(provider, l->provider) == 0 && !l->label[0] && l->available) {
        pic_model pm;
        pic_cred_used u;
        char probe[128], err[256];
        (void)snprintf(probe, sizeof probe, "%s/x", provider);
        pic_cred_model(NULL);
        if (pic_model_resolve(probe, &pm, err, sizeof err) == 0 && pic_cred_active(provider, pm.key_env, pm.key_literal, &u) == 0) {
            (void)snprintf(l->label, sizeof l->label, "%s", u.label);
        }
    }
    { /* filter (for --list-models FILTER) and which key the model would use: a rule, else the provider's */
        char model[PIC_CRED_RULE_CAP] = "", cred[PIC_CRED_NAME_CAP] = "";
        sqlite3_stmt *id = NULL;
        const pic_cred_rule *r = NULL;
        sqlite3 *mem = sqlite3_db_handle(l->q);
        int matched = 1;
        if (sqlite3_prepare_v2(mem, "SELECT json_extract(?1, '$.id'), coalesce(json_extract(?1, '$.name'), '')", -1, &id, NULL) ==
            SQLITE_OK) {
            sqlite3_bind_text(id, 1, json, -1, SQLITE_STATIC);
            if (sqlite3_step(id) == SQLITE_ROW && sqlite3_column_text(id, 0)) {
                const char *mid = (const char *)sqlite3_column_text(id, 0);
                const char *mname = sqlite3_column_text(id, 1) ? (const char *)sqlite3_column_text(id, 1) : "";
                (void)snprintf(model, sizeof model, "%s/%s", provider, mid);
                matched = main_model_matches(l->filter, model, mid, mname);
                if (matched) {
                    r = pic_cred_rule_for(l->rules, l->nrules, model);
                }
            } else if (l->filter && *l->filter) {
                matched = 0;
            }
        }
        sqlite3_finalize(id);
        if (!matched) {
            return 0;
        }
        if (r) {
            (void)snprintf(cred, sizeof cred, "%s:%s", provider, r->label);
        } else if (l->label[0]) {
            (void)snprintf(cred, sizeof cred, "%s:%s", provider, l->label);
        }
        sqlite3_bind_text(l->q, 6, cred[0] ? cred : NULL, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(l->q, 7, r ? "rule" : cred[0] ? "provider" : NULL, -1, SQLITE_STATIC);
        sqlite3_bind_text(l->q, 8, r ? r->pattern : NULL, -1, SQLITE_TRANSIENT);
    }
    sqlite3_bind_text(l->q, 5, l->key, -1, SQLITE_STATIC);
    sqlite3_bind_text(l->q, 1, json, -1, SQLITE_STATIC);
    sqlite3_bind_text(l->q, 2, provider, -1, SQLITE_STATIC);
    sqlite3_bind_int(l->q, 3, l->available);
    pic_model_thinking_json(json, levels, sizeof levels);
    sqlite3_bind_text(l->q, 4, levels, -1, SQLITE_STATIC);
    if (sqlite3_step(l->q) == SQLITE_ROW) {
        printf("%s\n", (const char *)sqlite3_column_text(l->q, l->json ? 0 : 1));
    }
    sqlite3_reset(l->q);
    return 0;
}

/* ---- pic profiles: a name for a model, a key and a thinking level --------- */

static int print_profile(void *ctx, const char *name, const char *model, const char *key, const char *thinking) {
    int *json = ctx;
    if (*json) {
        printf("{\"profile\":\"%s\",\"model\":\"%s\",\"key\":%s%s%s,\"thinking\":%s%s%s}\n", name, model, *key ? "\"" : "",
               *key ? key : "null", *key ? "\"" : "", *thinking ? "\"" : "", *thinking ? thinking : "null", *thinking ? "\"" : "");
    } else {
        printf("%-16s %s%s%s%s%s\n", name, model, *key ? "  key " : "", key, *thinking ? "  thinking " : "", thinking);
    }
    return 0;
}

/* A profile's name: 1-32 of a-z, 0-9, '-' and '_', and not a model or provider pic knows. 0, or -1 said. */
static int profile_name_ok(const char *name) {
    pic_model m;
    char err[PIC_ERR_CAP], probe[80];
    size_t n = strlen(name);
    if (n < 1 || n > 32 || strspn(name, "abcdefghijklmnopqrstuvwxyz0123456789-_") != n) {
        fputs("pic: a profile's name is 1-32 of a-z, 0-9, - and _\n", stderr);
        return -1;
    }
    (void)snprintf(probe, sizeof probe, "%s/x", name);
    if ((pic_model_resolve(probe, &m, err, sizeof err) == 0 && strcmp(m.provider, name) == 0)) {
        fprintf(stderr, "pic: %s is a provider's name; a profile needs another\n", name);
        return -1;
    }
    return 0;
}

/* pic profiles [list] [--json] | set NAME --model M [--key L] [--thinking T] [--json] | remove NAME [--json]. */
static int profiles_command(int argc, char **argv) {
    const char *name = NULL, *model = NULL, *key = NULL, *thinking = NULL, *verb = argc ? argv[0] : "list";
    int json = 0, rc;
    pic_model m;
    char err[PIC_ERR_CAP], full[200];
    for (int i = argc ? 1 : 0; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) {
            json = 1;
        } else if (strcmp(argv[i], "--model") == 0 && i + 1 < argc) {
            model = argv[++i];
        } else if (strcmp(argv[i], "--key") == 0 && i + 1 < argc) {
            key = argv[++i];
        } else if (strcmp(argv[i], "--thinking") == 0 && i + 1 < argc) {
            thinking = argv[++i];
        } else if (!name && argv[i][0] != '-') {
            name = argv[i];
        } else {
            return usage();
        }
    }
    if (strcmp(verb, "--json") == 0) {
        json = 1;
        verb = "list";
    }
    if (strcmp(verb, "list") == 0 && !name) {
        return pic_profiles_each(print_profile, &json) == 0 ? 0 : 1;
    }
    if (strcmp(verb, "remove") == 0 && name) {
        if ((rc = pic_profile_set(name, NULL, NULL, NULL)) < 0) {
            fputs("pic: cannot write ~/.pic/pic.sqlite\n", stderr);
            return 1;
        }
        if (json) {
            printf("{\"profile\":\"%s\",\"removed\":%s}\n", name, rc ? "true" : "false");
        } else {
            printf(rc ? "Removed the profile %s.\n" : "No profile named %s.\n", name);
        }
        return 0;
    }
    if (strcmp(verb, "set") != 0 || !name || !model) {
        fputs("usage: pic profiles [list] | set NAME --model MODEL [--key LABEL] [--thinking LEVEL] | remove NAME [--json]\n",
              stderr);
        return 2;
    }
    if (profile_name_ok(name) != 0) {
        return 2;
    }
    if (pic_model_resolve(model, &m, err, sizeof err) != 0) {
        fprintf(stderr, "pic: %s\n", err);
        return 1;
    }
    (void)snprintf(full, sizeof full, "%s/%s", m.provider, m.id);
    if (key && !pic_cred_has(m.provider, key, m.key_env, m.key_literal)) {
        fprintf(stderr, "pic: no key \"%s\" for %s (pic auth status lists its keys)\n", key, m.provider);
        return 1;
    }
    if (thinking && pic_thinking_index(thinking) < 0) {
        fprintf(stderr, "pic: unknown thinking level %s\n", thinking);
        return 1;
    }
    if ((rc = pic_profile_set(name, full, key, thinking)) < 0) {
        fputs("pic: cannot write ~/.pic/pic.sqlite\n", stderr);
        return 1;
    }
    if (json) {
        printf("{\"profile\":\"%s\",\"model\":\"%s\",\"credential\":%s%s%s%s%s,\"thinking\":%s%s%s,\"changed\":%s}\n", name, full,
               key ? "\"" : "null", key ? m.provider : "", key ? ":" : "", key ? key : "", key ? "\"" : "", thinking ? "\"" : "",
               thinking ? thinking : "null", thinking ? "\"" : "", rc ? "true" : "false");
    } else {
        printf("Profile %s: %s%s%s%s%s.\n", name, full, key ? ", key " : "", key ? key : "", thinking ? ", thinking " : "",
               thinking ? thinking : "");
    }
    return 0;
}

/* pic models: the catalog (Pi's) plus the models file, for providers with a
 * key unless --all; --refresh fetches fresher lists first. */
static int models_use(int argc, char **argv);

static int list_models_run(int json, int all, int refresh, const char *filter, const char *provider_filter) {
    main_listing l;
    sqlite3 *db = NULL;
    memset(&l, 0, sizeof l);
    l.json = json;
    l.all = all;
    l.filter = filter;
    l.provider_filter = provider_filter;
    if (refresh) {
        char err[PIC_ERR_CAP];
        if (pic_catalog_refresh(1, err, sizeof err) != 0) {
            fprintf(stderr, "pic: model catalog: %s (showing what is stored)\n", err);
        }
    }
    if (sqlite3_open(":memory:", &db) != SQLITE_OK ||
        sqlite3_prepare_v2(db,
                           "SELECT iif(e IS NULL, o, json_set(o, '$.endpoint', e)), t FROM (SELECT"
                           " json_object('model', ?2 || '/' || json_extract(?1, '$.id'), 'provider', ?2,"
                           " 'id', json_extract(?1, '$.id'), 'name', coalesce(json_extract(?1, '$.name'), json_extract(?1, '$.id')),"
                           " 'contextWindow', json_extract(?1, '$.contextWindow'),"
                           " 'reasoning', json(iif(json_extract(?1, '$.reasoning'), 'true', 'false')), 'thinkingLevels', json(?4),"
                           " 'cost', json(coalesce(json_extract(?1, '$.cost'),"
                           "   '{\"input\":0,\"output\":0,\"cacheRead\":0,\"cacheWrite\":0}')),"
                           " 'available', json(iif(?3, 'true', 'false')), 'key', ?5, 'credential', ?6, 'bound_by', ?7,"
                           " 'rule', ?8) AS o,"
                           " json_extract(?1, '$.endpoint') AS e,"
                           " printf('%-48s %s', ?2 || '/' || json_extract(?1, '$.id'),"
                           "   coalesce(json_extract(?1, '$.name'), 'from ' || json_extract(?1, '$.endpoint')"
                           "     || CASE WHEN json_type(?1, '$.wire') = 'text' THEN ' (' || json_extract(?1, '$.wire') || ')' ELSE '' END, '')"
                           "   || CASE WHEN ?3 THEN '' ELSE '  (no key)' END) AS t)",
                           -1, &l.q, NULL) != SQLITE_OK) {
        sqlite3_close(db);
        return 1;
    }
    l.nrules = pic_cred_rules(&l.rules);
    (void)pic_catalog_each(list_model, &l);
    l.provider[0] = '\0';
    (void)pic_models_each_user(list_model, &l);
    l.provider[0] = '\0';
    (void)pic_endpoint_models_each(list_model, &l);
    free(l.rules);
    sqlite3_finalize(l.q);
    sqlite3_close(db);
    return 0;
}

static int models_command(int argc, char **argv) {
    int json = 0, all = 0, refresh = 0;
    if (argc >= 1 && is_help_flag(argv[0])) {
        fputs("usage: pic models [--json] [--all] [--refresh]\n"
              "       pic models use NAME [--key LABEL] [--json]\n"
              "       pic models --default NAME | --last NAME | --thinking-default LEVEL\n",
              stdout);
        return 0;
    }
    if (argc >= 1 && strcmp(argv[0], "use") == 0) {
        return models_use(argc - 1, argv + 1);
    }
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) {
            json = 1;
        } else if (strcmp(argv[i], "--all") == 0) {
            all = 1;
        } else if (strcmp(argv[i], "--refresh") == 0) {
            refresh = 1;
        } else if ((strcmp(argv[i], "--default") == 0 || strcmp(argv[i], "--last") == 0) && i + 1 < argc) {
            pic_model m;
            int last = strcmp(argv[i], "--last") == 0;
            char err[PIC_ERR_CAP];
            if (pic_model_resolve(argv[i + 1], &m, err, sizeof err) != 0) {
                fprintf(stderr, "pic: %s\n", err);
                return 1;
            }
            int bad = last ? pic_model_remember(argv[i + 1])
                           : (set_setting("defaultModel", argv[i + 1]) != 0 || set_setting("lastModel", NULL) != 0);
            if (bad) {
                fprintf(stderr, "pic: cannot save the setting in ~/.pic/pic.sqlite\n");
                return 1;
            }
            printf("default model: %s\n", argv[i + 1]);
            return 0;
        } else if (strcmp(argv[i], "--thinking-default") == 0 && i + 1 < argc) {
            if (pic_thinking_index(argv[i + 1]) < 0) {
                char list[128];
                level_names(list, sizeof list, pic_thinking_names, PIC_THINKING_LEVELS);
                fprintf(stderr, "pic: unknown thinking level %s (%s)\n", argv[i + 1], list);
                return 1;
            }
            if (set_setting("defaultThinkingLevel", argv[i + 1]) != 0) {
                fprintf(stderr, "pic: cannot save the setting in ~/.pic/pic.sqlite\n");
                return 1;
            }
            printf("default thinking level: %s\n", argv[i + 1]);
            return 0;
        } else {
            return usage();
        }
    }
    return list_models_run(json, all, refresh, NULL, NULL);
}

/* ---- pic endpoints: saved model endpoints (endpoints.h) --------------------- */

static long read_key(const char *prompt, char *key, size_t cap, char *err, size_t errcap);

static int print_endpoint(void *ctx, const pic_endpoint *e) {
    char when[32] = "never fetched";
    int *n = ctx;
    if (e->fetched_ms) {
        time_t t = (time_t)(e->fetched_ms / 1000);
        struct tm tm;
        if (localtime_r(&t, &tm)) {
            (void)strftime(when, sizeof when, "fetched %Y-%m-%d %H:%M", &tm);
        }
    }
    char user[PIC_CRED_KEY_CAP], how[PIC_CRED_KEY_CAP + 32] = ", key stored";
    const char *api = e->api && strcmp(e->api, PIC_ENDPOINT_API_DEFAULT) != 0 ? e->api : NULL;
    const char *ca = e->ca_file && *e->ca_file ? e->ca_file : NULL;
    int has_mgmt = pic_endpoint_mgmt_stored(e->name);
    if (!pic_cred_stored(e->name)) {
        how[0] = '\0';
    } else if (pic_endpoint_basic_user(e->name, user, sizeof user)) {
        (void)snprintf(how, sizeof how, ", user %s, password set", user);
    }
    printf("%-16s %s  %d model%s, %s%s%s%s%s%s%s\n", e->name, e->url, e->count, e->count == 1 ? "" : "s", when,
           api ? ", " : "", api ? api : "", ca ? ", ca " : "", ca ? ca : "", how,
           has_mgmt ? ", mgmt key stored" : "");
    if (e->error) {
        printf("%-16s the last refresh failed, so this list is older: %s\n", "", e->error);
    }
    ++*n;
    return 0;
}

static int endpoint_name(void *ctx, const pic_endpoint *e) {
    char *out = ctx;
    size_t used = strlen(out);
    (void)snprintf(out + used, 4096 - used, "%s\n", e->name);
    return 0;
}

static int endpoints_usage(FILE *out, int rc) {
    fputs("usage: pic endpoints [list] [--json]\n"
          "       pic endpoints add NAME URL [--api API] [--key | --basic] [--ca PATH] [--mgmt-key [none]]\n"
          "       pic endpoints remove NAME\n"
          "       pic endpoints refresh [NAME]\n",
          out);
    return rc;
}

/* pic endpoints [list] [--json] | add NAME URL [--api API] [--key | --basic] [--ca PATH] | remove NAME | refresh [NAME]. */
static int endpoints_command(int argc, char **argv) {
    char err[PIC_ERR_CAP];
    int count = 0;
    if (argc >= 1 && is_help_flag(argv[0])) {
        return endpoints_usage(stdout, 0);
    }
    if (argc == 0 || strcmp(argv[0], "list") == 0 || (argc == 1 && strcmp(argv[0], "--json") == 0)) {
        int as_json = json_events;
        if (argc == 1 && strcmp(argv[0], "--json") == 0) {
            as_json = 1;
        } else if (argc == 2 && strcmp(argv[0], "list") == 0 && strcmp(argv[1], "--json") == 0) {
            as_json = 1;
        } else if (argc > 1) {
            return endpoints_usage(stderr, 2);
        }
        if (as_json) {
            pic_rpc_call call;
            memset(&call, 0, sizeof call);
            if (pic_get_endpoints_rpc.answer(&call) != 0) {
                fprintf(stderr, "pic: %s\n", call.err[0] ? call.err : "cannot read ~/.pic/pic.sqlite");
                return 1;
            }
            puts(call.data);
            free(call.data);
            return 0;
        }
        {
            int n = 0;
            if (pic_endpoints_each(print_endpoint, &n) != 0) {
                fputs("pic: cannot read ~/.pic/pic.sqlite\n", stderr);
                return 1;
            }
            if (n == 0) {
                puts("No saved endpoints (pic endpoints add NAME URL saves one).");
            }
            return 0;
        }
    }
    if (strcmp(argv[0], "add") == 0 && argc >= 3) {
        char key[2 * PIC_CRED_KEY_CAP], user[2 * PIC_CRED_KEY_CAP], mgmt_key[2 * PIC_CRED_KEY_CAP];
        char prompt[160], norm[PIC_ENDPOINT_URL_CAP], ca_norm[PIC_ENDPOINT_CA_CAP] = "";
        const char *api = NULL, *ca = NULL, *capi, *nondef;
        int rc, want_key = 0, basic = 0, want_mgmt = 0, clear_mgmt = 0, seen_mgmt = 0;
        for (int j = 3; j < argc; j++) {
            if (strcmp(argv[j], "--key") == 0 || strcmp(argv[j], "--basic") == 0) {
                int is_basic = strcmp(argv[j], "--basic") == 0;
                if (j + 1 < argc && strcmp(argv[j + 1], "--api") != 0 && strcmp(argv[j + 1], "--ca") != 0 &&
                    strcmp(argv[j + 1], "--key") != 0 && strcmp(argv[j + 1], "--basic") != 0 &&
                    strcmp(argv[j + 1], "--mgmt-key") != 0) {
                    fprintf(stderr,
                            "pic: %s takes no value: pic asks for it with echo off (or reads it from stdin), so it stays out of your shell history\n",
                            argv[j]);
                    return 2;
                }
                if (want_key || basic) {
                    fprintf(stderr, "pic: %s %s\n", argv[j],
                            (is_basic && basic) || (!is_basic && want_key) ? "given more than once"
                                                                           : "cannot be combined with the other auth flag");
                    return 2;
                }
                want_key = !is_basic;
                basic = is_basic;
            } else if (strcmp(argv[j], "--mgmt-key") == 0) {
                if (seen_mgmt) {
                    fputs("pic: --mgmt-key given more than once\n", stderr);
                    return 2;
                }
                seen_mgmt = 1;
                if (j + 1 < argc && strcmp(argv[j + 1], "none") == 0) {
                    clear_mgmt = 1;
                    j++;
                } else if (j + 1 < argc && strcmp(argv[j + 1], "--api") != 0 && strcmp(argv[j + 1], "--ca") != 0 &&
                           strcmp(argv[j + 1], "--key") != 0 && strcmp(argv[j + 1], "--basic") != 0 &&
                           strcmp(argv[j + 1], "--mgmt-key") != 0) {
                    fputs("pic: --mgmt-key takes no value (except none to clear): pic asks for it with echo off (or reads it from stdin), so it stays out of your shell history\n",
                          stderr);
                    return 2;
                } else {
                    want_mgmt = 1;
                }
            } else if (strcmp(argv[j], "--api") == 0) {
                if (api) {
                    fputs("pic: --api given more than once\n", stderr);
                    return 2;
                }
                if (j + 1 >= argc) {
                    fputs("pic: --api needs a value (openai-completions, anthropic-messages or openai-responses)\n", stderr);
                    return 2;
                }
                api = argv[++j];
            } else if (strcmp(argv[j], "--ca") == 0) {
                if (ca) {
                    fputs("pic: --ca given more than once\n", stderr);
                    return 2;
                }
                if (j + 1 >= argc) {
                    fputs("pic: --ca needs a file path\n", stderr);
                    return 2;
                }
                ca = argv[++j];
            } else {
                return usage();
            }
        }
        int clear_ca = ca && strcmp(ca, "none") == 0;
        if (pic_endpoint_name_check(argv[1], err, sizeof err) != 0 ||
            pic_endpoint_url_check(argv[2], norm, sizeof norm, err, sizeof err) != 0 ||
            !(capi = pic_endpoint_api_check(api, err, sizeof err)) ||
            (ca && !clear_ca && pic_endpoint_ca_check(ca, ca_norm, sizeof ca_norm, err, sizeof err) != 0)) {
            fprintf(stderr, "pic: %s\n", err);
            return 2;
        }
        if (want_mgmt && !pic_endpoint_is_loopback(norm)) {
            fputs("pic: --mgmt-key is allowed only for loopback endpoints (127.0.0.1, localhost, [::1])\n", stderr);
            return 2;
        }
        key[0] = user[0] = mgmt_key[0] = '\0';
        if (basic) {
            (void)snprintf(prompt, sizeof prompt, "User for %s: ", argv[1]);
            if (read_key(prompt, user, sizeof user, err, sizeof err) < 0) {
                fprintf(stderr, "pic: %s\n", err);
                return 1;
            }
            (void)snprintf(prompt, sizeof prompt, "Password for %s: ", argv[1]);
        } else {
            (void)snprintf(prompt, sizeof prompt, "API key for %s: ", argv[1]);
        }
        if ((want_key || basic) && read_key(prompt, key, sizeof key, err, sizeof err) < 0) {
            pic_cred_wipe(key, sizeof key);
            pic_cred_wipe(user, sizeof user);
            fprintf(stderr, "pic: %s\n", err);
            return 1;
        }
        if (want_key && !key[0] && !isatty(STDIN_FILENO)) {
            pic_cred_wipe(key, sizeof key);
            pic_cred_wipe(user, sizeof user);
            fputs("pic: the key is empty (pipe the key on stdin when not on a terminal)\n", stderr);
            return 1;
        }
        if (want_mgmt) {
            (void)snprintf(prompt, sizeof prompt, "Management key for %s: ", argv[1]);
            if (read_key(prompt, mgmt_key, sizeof mgmt_key, err, sizeof err) < 0) {
                pic_cred_wipe(key, sizeof key);
                pic_cred_wipe(user, sizeof user);
                pic_cred_wipe(mgmt_key, sizeof mgmt_key);
                fprintf(stderr, "pic: %s\n", err);
                return 1;
            }
            if (!mgmt_key[0] && !isatty(STDIN_FILENO)) {
                pic_cred_wipe(key, sizeof key);
                pic_cred_wipe(user, sizeof user);
                pic_cred_wipe(mgmt_key, sizeof mgmt_key);
                fputs("pic: the management key is empty (pipe the management key on stdin when not on a terminal)\n", stderr);
                return 1;
            }
        }
        rc = pic_endpoint_add(argv[1], norm, capi, clear_ca ? "" : ca ? ca_norm : NULL, basic ? user : NULL,
                              (want_key || basic) ? key : NULL, clear_mgmt ? "" : want_mgmt ? mgmt_key : NULL, &count, err,
                              sizeof err);
        pic_cred_wipe(key, sizeof key);
        pic_cred_wipe(user, sizeof user);
        pic_cred_wipe(mgmt_key, sizeof mgmt_key);
        if (rc < 0) {
            fprintf(stderr, "pic: %s\n", err);
            return 1;
        }
        nondef = strcmp(capi, PIC_ENDPOINT_API_DEFAULT) != 0 ? capi : NULL;
        printf("Saved the endpoint %s (%s%s%s%s%s)%s%s.\n", argv[1], norm, nondef ? ", " : "", nondef ? nondef : "",
               ca_norm[0] ? ", ca " : "", ca_norm[0] ? ca_norm : "",
               basic ? " with its user and password, sealed in ~/.pic/pic.sqlite"
                     : want_key ? " with its key, sealed in ~/.pic/pic.sqlite" : "",
               want_mgmt ? (basic || want_key ? " (plus management key)" : " with its management key, sealed in ~/.pic/pic.sqlite")
                         : "");
        if (rc == 1) {
            fprintf(stderr, "pic: its models could not be fetched: %s (pic endpoints refresh %s tries again)\n", err, argv[1]);
            return 1;
        }
        printf("%d model%s, in /model as %s/MODEL. pic has not checked that each one answers.\n", count,
               count == 1 ? "" : "s", argv[1]);
        return 0;
    }
    if (strcmp(argv[0], "remove") == 0 && argc == 2) {
        int r = pic_endpoint_remove(argv[1]);
        if (r < 0) {
            fputs("pic: cannot remove the endpoint from ~/.pic/pic.sqlite\n", stderr);
            return 1;
        }
        if (r == 0) {
            fprintf(stderr, "pic: no endpoint is saved as %s (pic endpoints list)\n", argv[1]);
            return 1;
        }
        printf("Removed the endpoint %s and any key stored for it.\n", argv[1]);
        return 0;
    }
    if (strcmp(argv[0], "refresh") == 0 && argc <= 2) {
        char names[4096] = "";
        int failed = 0;
        if (argc == 2) {
            (void)snprintf(names, sizeof names, "%s\n", argv[1]);
        } else {
            (void)pic_endpoints_each(endpoint_name, names);
        }
        for (char *name = names, *nl; (nl = strchr(name, '\n')); name = nl + 1) {
            *nl = '\0';
            if (pic_endpoint_refresh(name, &count, err, sizeof err) != 0) {
                fprintf(stderr, "pic: %s: %s (the list it had is kept)\n", name, err);
                failed = 1;
            } else {
                printf("%s: %d model%s\n", name, count, count == 1 ? "" : "s");
            }
        }
        if (!names[0]) {
            puts("No saved endpoints (pic endpoints add NAME URL saves one).");
        }
        return failed;
    }
    return usage();
}

/* ---- pic harnesses: saved ACP harnesses (acp.h) ----------------------------- */

static int print_harness(void *ctx, const pic_acp_harness *h) {
    char when[40] = "not tested";
    char how[PIC_CRED_KEY_CAP + 32] = "";
    const char *where = strcmp(h->kind, "http") == 0 ? (h->url ? h->url : "") : (h->command_json ? h->command_json : "");
    const char *ca = h->ca_file && *h->ca_file ? h->ca_file : NULL;
    int *n = ctx;
    if (h->checked_ms) {
        time_t t = (time_t)(h->checked_ms / 1000);
        struct tm tm;
        if (localtime_r(&t, &tm)) {
            (void)strftime(when, sizeof when, "tested %Y-%m-%d %H:%M", &tm);
        }
    }
    if (h->has_key) {
        if (h->basic_user && *h->basic_user) {
            (void)snprintf(how, sizeof how, ", user %s, password set", h->basic_user);
        } else {
            (void)snprintf(how, sizeof how, ", key stored");
        }
    }
    printf("%-16s %-5s %s  %s%s%s%s%s%s%s%s\n", h->name, h->kind, where,
           h->agent_name && *h->agent_name ? h->agent_name : when,
           h->agent_name && *h->agent_name && h->agent_version && *h->agent_version ? " " : "",
           h->agent_name && *h->agent_name && h->agent_version && *h->agent_version ? h->agent_version : "",
           h->agent_name && *h->agent_name ? ", " : "", h->agent_name && *h->agent_name ? when : "",
           ca ? ", ca " : "", ca ? ca : "", how);
    if (h->error && *h->error) {
        printf("%-16s last test failed: %s\n", "", h->error);
    }
    if (h->quota_json && h->quota_json[0] == '[') {
        pic_quota_window wins[PIC_QUOTA_MAX_WINDOWS];
        int nw = pic_cred_windows_decode(h->quota_json, wins, PIC_QUOTA_MAX_WINDOWS);
        if (nw > 0) {
            char wtxt[240] = "";
            pic_keyhealth_windows_cli(wins, nw, (long long)(pic_platform_get()->wall_ns() / 1000000), wtxt,
                                      sizeof wtxt);
            if (wtxt[0]) {
                printf("%-16s quota: %s\n", "", wtxt);
            }
        }
    }
    ++*n;
    return 0;
}

/* Strips any leading "pic: " prefix so error printers never emit "pic: pic: ...". */
static const char *strip_pic_prefix(const char *s) {
    return (s && strncmp(s, "pic: ", 5) == 0) ? s + 5 : (s ? s : "");
}

static int harnesses_usage(FILE *out, int rc) {
    fputs("usage: pic harnesses [list [--json]]\n"
          "       pic harnesses add NAME -- COMMAND [ARGS...]\n"
          "       pic harnesses add NAME URL [--key | --basic] [--ca PATH]\n"
          "       pic harnesses test NAME\n"
          "       pic harnesses remove NAME\n",
          out);
    return rc;
}

/* pic harnesses [list [--json]] | add NAME -- CMD [ARGS...] | add NAME URL [--key|--basic] [--ca PATH] |
 * remove NAME | test NAME. */
static int harnesses_command(int argc, char **argv) {
    char err[PIC_ERR_CAP];
    if (argc >= 1 && (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0)) {
        return harnesses_usage(stdout, 0);
    }
    int list_mode = argc == 0 || strcmp(argv[0], "list") == 0 || (argc == 1 && strcmp(argv[0], "--json") == 0);
    if (list_mode) {
        int as_json = 0;
        if (argc == 1 && strcmp(argv[0], "--json") == 0) {
            as_json = 1;
        } else if (argc == 2 && strcmp(argv[0], "list") == 0 && strcmp(argv[1], "--json") == 0) {
            as_json = 1;
        } else if (argc > 1) {
            return harnesses_usage(stderr, 2);
        }
        if (as_json) {
            pic_rpc_call call;
            memset(&call, 0, sizeof call);
            if (pic_get_harnesses_rpc.answer(&call) != 0) {
                fprintf(stderr, "pic: %s\n", call.err[0] ? strip_pic_prefix(call.err) : "cannot read ~/.pic/pic.sqlite");
                return 1;
            }
            puts(call.data);
            free(call.data);
            return 0;
        }
        {
            int n = 0;
            if (pic_acp_harnesses_each(print_harness, &n) != 0) {
                fputs("pic: cannot read ~/.pic/pic.sqlite\n", stderr);
                return 1;
            }
            if (n == 0) {
                puts("No saved ACP harnesses (pic harnesses add NAME -- COMMAND or pic harnesses add NAME URL).");
            }
            return 0;
        }
    }
    if (strcmp(argv[0], "add") == 0 && argc >= 3) {
        if (strcmp(argv[2], "--") == 0) {
            if (argc < 4) {
                fputs("pic: pic harnesses add NAME -- COMMAND [ARGS...] requires a command after --\n", stderr);
                return 2;
            }
            if (pic_acp_harness_add_stdio(argv[1], (const char *const *)(void *)(argv + 3), (size_t)(argc - 3), err,
                                          sizeof err) != 0) {
                fprintf(stderr, "pic: %s\n", strip_pic_prefix(err));
                return 2;
            }
            printf("Saved the ACP harness %s (stdio: %s).\n", argv[1], argv[3]);
            return 0;
        }
        {
            char key[2 * PIC_CRED_KEY_CAP], user[2 * PIC_CRED_KEY_CAP];
            char prompt[160], norm[PIC_ENDPOINT_URL_CAP], ca_norm[PIC_ENDPOINT_CA_CAP] = "";
            const char *ca = NULL;
            int want_key = 0, basic = 0, clear_ca = 0, rc;
            for (int j = 3; j < argc; j++) {
                if (strcmp(argv[j], "--key") == 0 || strcmp(argv[j], "--basic") == 0) {
                    int is_basic = strcmp(argv[j], "--basic") == 0;
                    if (j + 1 < argc && strcmp(argv[j + 1], "--ca") != 0 && strcmp(argv[j + 1], "--key") != 0 &&
                        strcmp(argv[j + 1], "--basic") != 0) {
                        fprintf(stderr,
                                "pic: %s takes no value: pic asks for it with echo off (or reads it from stdin), so it stays out of your shell history\n",
                                argv[j]);
                        return 2;
                    }
                    if (want_key || basic) {
                        fprintf(stderr, "pic: %s %s\n", argv[j],
                                (is_basic && basic) || (!is_basic && want_key) ? "given more than once"
                                                                               : "cannot be combined with the other auth flag");
                        return 2;
                    }
                    want_key = !is_basic;
                    basic = is_basic;
                } else if (strcmp(argv[j], "--ca") == 0) {
                    if (ca) {
                        fputs("pic: --ca given more than once\n", stderr);
                        return 2;
                    }
                    if (j + 1 >= argc) {
                        fputs("pic: --ca needs a file path\n", stderr);
                        return 2;
                    }
                    ca = argv[++j];
                } else {
                    return harnesses_usage(stderr, 2);
                }
            }
            clear_ca = ca && strcmp(ca, "none") == 0;
            if (pic_acp_name_check(argv[1], err, sizeof err) != 0 ||
                pic_endpoint_url_check(argv[2], norm, sizeof norm, err, sizeof err) != 0 ||
                (ca && !clear_ca && pic_endpoint_ca_check(ca, ca_norm, sizeof ca_norm, err, sizeof err) != 0)) {
                fprintf(stderr, "pic: %s\n", strip_pic_prefix(err));
                return 2;
            }
            key[0] = user[0] = '\0';
            if (basic) {
                (void)snprintf(prompt, sizeof prompt, "User for %s: ", argv[1]);
                if (read_key(prompt, user, sizeof user, err, sizeof err) < 0) {
                    fprintf(stderr, "pic: %s\n", strip_pic_prefix(err));
                    return 1;
                }
                (void)snprintf(prompt, sizeof prompt, "Password for %s: ", argv[1]);
            } else {
                (void)snprintf(prompt, sizeof prompt, "API key for %s: ", argv[1]);
            }
            if ((want_key || basic) && read_key(prompt, key, sizeof key, err, sizeof err) < 0) {
                pic_cred_wipe(key, sizeof key);
                pic_cred_wipe(user, sizeof user);
                fprintf(stderr, "pic: %s\n", strip_pic_prefix(err));
                return 1;
            }
            if (want_key && !key[0] && !isatty(STDIN_FILENO)) {
                pic_cred_wipe(key, sizeof key);
                pic_cred_wipe(user, sizeof user);
                fputs("pic: the key is empty (pipe the key on stdin when not on a terminal)\n", stderr);
                return 1;
            }
            rc = pic_acp_harness_add_http(argv[1], norm, clear_ca ? "" : ca ? ca_norm : NULL, basic ? user : NULL,
                                          (want_key || basic) ? key : NULL, err, sizeof err);
            pic_cred_wipe(key, sizeof key);
            pic_cred_wipe(user, sizeof user);
            if (rc != 0) {
                fprintf(stderr, "pic: %s\n", strip_pic_prefix(err));
                return 1;
            }
            printf("Saved the ACP harness %s (%s%s%s)%s.\n", argv[1], norm, ca_norm[0] ? ", ca " : "",
                   ca_norm[0] ? ca_norm : "",
                   basic ? " with its user and password, sealed in ~/.pic/pic.sqlite"
                         : want_key ? " with its key, sealed in ~/.pic/pic.sqlite" : "");
            return 0;
        }
    }
    if (strcmp(argv[0], "remove") == 0 && argc == 2) {
        int r = pic_acp_harness_remove(argv[1]);
        if (r < 0) {
            fputs("pic: cannot remove the harness from ~/.pic/pic.sqlite\n", stderr);
            return 1;
        }
        if (r == 0) {
            fprintf(stderr, "pic: no harness is saved as %s (pic harnesses list)\n", argv[1]);
            return 1;
        }
        printf("Removed the ACP harness %s and any key stored for it.\n", argv[1]);
        return 0;
    }
    if (strcmp(argv[0], "test") == 0 && argc == 2) {
        char summary[256] = "";
        if (pic_acp_harness_test(argv[1], summary, sizeof summary, err, sizeof err) != 0) {
            const char *e = strip_pic_prefix(err);
            if (strcmp(argv[1], "pic") == 0) {
                fprintf(stderr, "pic: harness %s: %s\n", argv[1], e);
            } else {
                fprintf(stderr, "pic: %s: %s\n", argv[1], e);
            }
            return 1;
        }
        printf("%s: %s\n", argv[1], summary);
        return 0;
    }
    return harnesses_usage(stderr, 2);
}

/* ---- pic agents: list, inspect, steer, stop, allow, deny subagents (subagent.h) ------------ */

static int agents_usage(FILE *out, int rc) {
    fputs("usage: pic agents [list [--json]]\n"
          "       pic agents inspect ID\n"
          "       pic agents steer ID [--queue | --interrupt] MESSAGE...\n"
          "       pic agents stop ID [--cancel]\n"
          "       pic agents allow ID [--always]\n"
          "       pic agents deny ID\n",
          out);
    return rc;
}

static int agents_command(const char *db_path, int argc, char **argv) {
    char err[PIC_ERR_CAP] = "";
    if (argc >= 1 && (strcmp(argv[0], "-h") == 0 || strcmp(argv[0], "--help") == 0)) {
        return agents_usage(stdout, 0);
    }
    int list_mode = argc == 0 || strcmp(argv[0], "list") == 0 || (argc == 1 && strcmp(argv[0], "--json") == 0);
    if (list_mode) {
        int as_json = 0;
        char *arr;
        if (argc == 1 && strcmp(argv[0], "--json") == 0) {
            as_json = 1;
        } else if (argc == 2 && strcmp(argv[0], "list") == 0 && strcmp(argv[1], "--json") == 0) {
            as_json = 1;
        } else if (argc > 1) {
            return agents_usage(stderr, 2);
        }
        arr = pic_subagent_list_json(db_path, NULL, 1, err, sizeof err);
        if (!arr) {
            fprintf(stderr, "pic: %s\n", err[0] ? strip_pic_prefix(err) : "cannot read subagents");
            return 1;
        }
        if (as_json) {
            printf("{\"subagents\":%s}\n", arr);
            free(arr);
            return 0;
        }
        {
            sqlite3 *mem = NULL;
            sqlite3_stmt *q = NULL;
            int n = 0;
            if (sqlite3_open(":memory:", &mem) == SQLITE_OK &&
                sqlite3_prepare_v2(
                    mem,
                    "SELECT json_extract(value,'$.id'), coalesce(json_extract(value,'$.kind'),''),"
                    " coalesce(json_extract(value,'$.harness'),'pic'), coalesce(json_extract(value,'$.transport'),'stdio'),"
                    " coalesce(json_extract(value,'$.contextMode'),'fresh'), json_extract(value,'$.state'),"
                    " coalesce(json_extract(value,'$.activeTool'),''), coalesce(json_extract(value,'$.title'),''),"
                    " coalesce(json_extract(value,'$.costUsd'), 0.0), coalesce(json_extract(value,'$.hasCost'), 0),"
                    " coalesce(json_extract(value,'$.descendants'), '[]')"
                    " FROM json_each(?1)",
                    -1, &q, NULL) == SQLITE_OK) {
                sqlite3_bind_text(q, 1, arr, -1, SQLITE_STATIC);
                while (sqlite3_step(q) == SQLITE_ROW) {
                    const char *id = (const char *)sqlite3_column_text(q, 0);
                    const char *kind = (const char *)sqlite3_column_text(q, 1);
                    const char *har = (const char *)sqlite3_column_text(q, 2);
                    const char *trans = (const char *)sqlite3_column_text(q, 3);
                    const char *ctxm = (const char *)sqlite3_column_text(q, 4);
                    const char *st = (const char *)sqlite3_column_text(q, 5);
                    const char *atool = (const char *)sqlite3_column_text(q, 6);
                    const char *title = (const char *)sqlite3_column_text(q, 7);
                    double cost = sqlite3_column_double(q, 8);
                    int has_cost = sqlite3_column_int(q, 9);
                    const char *desc = (const char *)sqlite3_column_text(q, 10);
                    char c_id[72], c_st[32], c_atool[180], c_title[256], kbuf[32], actbuf[260], cbuf[32];
                    char col_id[32], col_act[40];
                    int is_sub = (kind && *kind) ? (strcmp(kind, "subagent") == 0) : (har && strcmp(har, "pic") == 0);
                    int is_fork = is_sub && ctxm && strcmp(ctxm, "fork") == 0;
                    int is_rem = trans && strcmp(trans, "remote") == 0;
                    pic_acp_sanitize(id ? id : "", c_id, sizeof c_id, sizeof c_id - 1);
                    pic_acp_sanitize(st ? st : "", c_st, sizeof c_st, sizeof c_st - 1);
                    pic_acp_sanitize(atool ? atool : "", c_atool, sizeof c_atool, sizeof c_atool - 1);
                    pic_acp_sanitize(title ? title : "", c_title, sizeof c_title, sizeof c_title - 1);
                    if (is_sub) {
                        if (is_fork && is_rem) {
                            (void)snprintf(kbuf, sizeof kbuf, "subagent (fork, remote)");
                        } else if (is_fork) {
                            (void)snprintf(kbuf, sizeof kbuf, "subagent (fork)");
                        } else if (is_rem) {
                            (void)snprintf(kbuf, sizeof kbuf, "subagent (remote)");
                        } else {
                            (void)snprintf(kbuf, sizeof kbuf, "subagent");
                        }
                    } else {
                        (void)snprintf(kbuf, sizeof kbuf, "%s", is_rem ? "subharness (remote)" : "subharness");
                    }
                    if (strcmp(c_st, "running") == 0 && c_atool[0]) {
                        (void)snprintf(actbuf, sizeof actbuf, "%s", c_atool);
                    } else {
                        (void)snprintf(actbuf, sizeof actbuf, "%s", c_title);
                    }
                    if (strlen(c_id) > 28) {
                        size_t clip = pic_utf8_clip(c_id, 25);
                        (void)snprintf(col_id, sizeof col_id, "%.*s...", (int)clip, c_id);
                    } else {
                        (void)snprintf(col_id, sizeof col_id, "%s", c_id);
                    }
                    if (strlen(actbuf) > 32) {
                        size_t clip = pic_utf8_clip(actbuf, 29);
                        (void)snprintf(col_act, sizeof col_act, "%.*s...", (int)clip, actbuf);
                    } else {
                        (void)snprintf(col_act, sizeof col_act, "%s", actbuf);
                    }
                    if (has_cost) {
                        (void)snprintf(cbuf, sizeof cbuf, "$%.4f", cost);
                    } else {
                        (void)snprintf(cbuf, sizeof cbuf, "-");
                    }
                    if (n == 0) {
                        printf("%-28.28s %-24.24s %-16.16s %-32.32s %s\n", "NAME", "KIND", "STATE", "ACTIVITY / TITLE",
                               "COST");
                    }
                    printf("%-28.28s %-24.24s %-16.16s %-32.32s %s\n", col_id, kbuf, c_st, col_act, cbuf);
                    if (desc && *desc == '[' && strcmp(desc, "[]") != 0) {
                        sqlite3_stmt *dq = NULL;
                        if (sqlite3_prepare_v2(
                                mem,
                                "SELECT coalesce(json_extract(value,'$.childSessionId'),''),"
                                " coalesce(json_extract(value,'$.state'),''),"
                                " coalesce(json_extract(value,'$.title'),'') FROM json_each(?1)",
                                -1, &dq, NULL) == SQLITE_OK) {
                            sqlite3_bind_text(dq, 1, desc, -1, SQLITE_STATIC);
                            while (sqlite3_step(dq) == SQLITE_ROW) {
                                const char *cid = (const char *)sqlite3_column_text(dq, 0);
                                const char *cst = (const char *)sqlite3_column_text(dq, 1);
                                const char *ctitle = (const char *)sqlite3_column_text(dq, 2);
                                char c_cid[64], c_cst[32], c_ctitle[256], col_cid[28], col_ctitle[40];
                                pic_acp_sanitize(cid ? cid : "", c_cid, sizeof c_cid, sizeof c_cid - 1);
                                pic_acp_sanitize(cst ? cst : "", c_cst, sizeof c_cst, sizeof c_cst - 1);
                                pic_acp_sanitize(ctitle ? ctitle : "", c_ctitle, sizeof c_ctitle,
                                                 sizeof c_ctitle - 1);
                                if (strlen(c_cid) > 23) {
                                    size_t clip = pic_utf8_clip(c_cid, 20);
                                    (void)snprintf(col_cid, sizeof col_cid, "%.*s...", (int)clip, c_cid);
                                } else {
                                    (void)snprintf(col_cid, sizeof col_cid, "%s", c_cid);
                                }
                                if (strlen(c_ctitle) > 32) {
                                    size_t clip = pic_utf8_clip(c_ctitle, 29);
                                    (void)snprintf(col_ctitle, sizeof col_ctitle, "%.*s...", (int)clip, c_ctitle);
                                } else {
                                    (void)snprintf(col_ctitle, sizeof col_ctitle, "%s", c_ctitle);
                                }
                                printf("  `- %-23.23s %-24.24s %-16.16s %-32.32s -\n", col_cid, "descendant", c_cst,
                                       col_ctitle);
                            }
                        }
                        sqlite3_finalize(dq);
                    }
                    n++;
                }
            }
            sqlite3_finalize(q);
            sqlite3_close(mem);
            free(arr);
            if (n == 0) {
                puts("No subagents recorded in this workspace.");
            }
            return 0;
        }
    }
    if (strcmp(argv[0], "inspect") == 0 && argc == 2) {
        char *obj = pic_subagent_inspect_json(db_path, argv[1], 0, PIC_SUBAGENT_INLINE_CAP, err, sizeof err);
        if (!obj) {
            fprintf(stderr, "pic: %s\n", err[0] ? strip_pic_prefix(err) : "cannot inspect subagent");
            return 1;
        }
        puts(obj);
        free(obj);
        return 0;
    }
    if (strcmp(argv[0], "steer") == 0 && argc >= 3) {
        sqlite3_str *ms = sqlite3_str_new(NULL);
        char *msg, st[24] = "";
        int rc, intr = 1, first_msg = 2;
        if (strcmp(argv[2], "--queue") == 0) {
            intr = 0;
            first_msg = 3;
        } else if (strcmp(argv[2], "--interrupt") == 0) {
            intr = 1;
            first_msg = 3;
        }
        if (first_msg >= argc) {
            sqlite3_free(sqlite3_str_finish(ms));
            return agents_usage(stderr, 2);
        }
        for (int k = first_msg; k < argc; k++) {
            if (k > first_msg) {
                sqlite3_str_appendall(ms, " ");
            }
            sqlite3_str_appendall(ms, argv[k]);
        }
        msg = sqlite3_str_finish(ms);
        rc = msg ? pic_subagent_steer(db_path, argv[1], msg, intr, 0, st, sizeof st, err, sizeof err) : -1;
        sqlite3_free(msg);
        if (rc != 0) {
            fprintf(stderr, "pic: %s\n", err[0] ? strip_pic_prefix(err) : "cannot steer subagent");
            return 1;
        }
        printf("%s subagent %s (%s).\n", intr ? "Steered" : "Queued message for", argv[1], st[0] ? st : "running");
        return 0;
    }
    if (strcmp(argv[0], "stop") == 0 && (argc == 2 || (argc == 3 && strcmp(argv[2], "--cancel") == 0))) {
        const char *act = (argc == 3) ? "cancel" : "terminate";
        char st[24] = "";
        if (pic_subagent_stop(db_path, argv[1], act, st, sizeof st, err, sizeof err) != 0) {
            fprintf(stderr, "pic: %s\n", err[0] ? strip_pic_prefix(err) : "cannot stop subagent");
            return 1;
        }
        printf("Subagent %s %s (%s).\n", argv[1], argc == 3 ? "cancelled" : "terminated", st);
        return 0;
    }
    if (strcmp(argv[0], "allow") == 0 && (argc == 2 || (argc == 3 && strcmp(argv[2], "--always") == 0))) {
        const char *dec = (argc == 3) ? "allow_always" : "allow";
        if (pic_subagent_permission(db_path, argv[1], dec, NULL, "terminal", err, sizeof err) != 0) {
            fprintf(stderr, "pic: %s\n", err[0] ? strip_pic_prefix(err) : "cannot approve subagent permission");
            return 1;
        }
        printf("Approved permission for subagent %s (%s).\n", argv[1], dec);
        return 0;
    }
    if (strcmp(argv[0], "deny") == 0 && argc == 2) {
        if (pic_subagent_permission(db_path, argv[1], "deny", NULL, "terminal", err, sizeof err) != 0) {
            fprintf(stderr, "pic: %s\n", err[0] ? strip_pic_prefix(err) : "cannot deny subagent permission");
            return 1;
        }
        printf("Denied permission for subagent %s.\n", argv[1]);
        return 0;
    }
    return agents_usage(stderr, 2);
}

/* This executable's path, for the TUI's child processes. */
static void self_path(const char *argv0, char *out, size_t cap) {
    const pic_platform *p = pic_platform_get();
    if (p->self_path && p->self_path(out, cap) == 0) {
        return;
    }
    if (!realpath(argv0, out)) {
        (void)snprintf(out, cap, "%s", argv0);
    }
}

/* A synopsis; every command and flag is in docs/reference/cli.md (pic help cli). */
static void print_usage(FILE *out) {
    fputs("usage: pic [options] [COMMAND]\n"
          "\n"
          "  pic                        the terminal interface in the current directory (tui)\n"
          "  pic tui [-c | --session ID | --harness NAME | --portal ID]   continue a session or portal\n"
          "  pic ask [-c] TEXT          run TEXT and print the answer\n"
          "  pic -p TEXT [@FILE]...     Pi's print mode: one prompt, the answer on stdout\n"
          "  pic chat                   a plain line prompt\n"
          "  pic --mode rpc             Pi's RPC mode: JSONL commands on stdin\n"
          "  pic bash COMMAND           run and journal a command, as ! does in the terminal\n"
          "  pic attach [-i] [-c | --session ID] [--format text]   watch (and steer) a running conversation\n"
          "  pic send [--session ID] steer TEXT   steer a conversation run elsewhere (or follow_up, abort)\n"
          "  pic loop [--session ID] 5m PROMPT | loop | loop stop L1   a prompt on a clock, the list\n"
          "  pic remote-control | rc [--session ID] [--ssh | --link]   open it on a paired phone (or over ssh)\n"
          "  pic remote [pair | devices | status | stop | install | unpair ID | ...]   phones, the relay\n"
          "\n"
          "  pic sessions | log [ID] | name ID NAME | fork ID --at ENTRY | compact [ID]\n"
          "  pic export --html ID | export --pi [DIR] | import PATH | import --claude PATH\n"
          "  pic models [--all] | models --default NAME | scoped-models --set PATTERN...\n"
          "  pic endpoints | endpoints add NAME URL [--api API] [--key|--basic] [--ca PATH] [--mgmt-key]\n"
          "  pic endpoints refresh [NAME] | endpoints remove NAME\n"
          "  pic mcp add NAME URL | mcp add NAME -- COMMAND | mcp list | mcp get NAME | mcp remove NAME\n"
          "  pic harnesses [add|test|remove] | agents [inspect|steer|stop|allow|deny] | acp [-C DIR]\n"
          "  pic auth login PROVIDER [--api-key] [--no-browser] | auth logout PROVIDER | auth status [--check]\n"
          "  pic auth rekey SOURCE      move the store's key: keychain, file or passphrase\n"
          "  pic login PROVIDER | logout PROVIDER | keys | auth reset [--yes]\n"
          "  pic settings [KEY [VALUE] | --unset KEY] | trust [yes | no]\n"
          "  pic prompts | skills | hooks | ps [--all] | usage --by-trial|--by-tool|--lapse | prune | bug TEXT\n"
          "  pic update [--status]      build and test trunk, then install it over this pic\n"
          "  pic help [TOPIC]           the manual and reference: pic help lists the topics\n"
          "\n"
          "options:\n"
          "  --model MODEL              provider/id (or --provider NAME --model ID); --list-models [FILTER]\n"
          "  --thinking LEVEL           off, minimal, low, medium, high, xhigh, max\n"
          "  --workspace DIR            the workspace (default: the current directory)\n"
          "  --json                     Pi's JSON events on stdout\n"
          "  --system-prompt TEXT|FILE  replace the system prompt (--append-system-prompt adds)\n"
          "  --tools LIST               only these tools, or +name/-name to change the default\n"
          "\n"
          "Every command and flag: pic help cli. Settings: pic help settings. Keys: pic help keys.\n",
          out);
}

static int usage(void) {
    print_usage(stderr);
    return 2;
}

static const char default_model[] = "anthropic/claude-sonnet-5-5";

/* Pi's defaultModelPerProvider (model-resolver.ts), in its order: with no
 * usable saved default, the first of these whose provider has a key that
 * worked, else one not known to fail, else any. Where Pi starts on a costly
 * coding model (OpenRouter, Moonshot) or its provider's dearest (DeepSeek, Anthropic),
 * pic starts on an inexpensive general one (docs/manual/differences-from-pi.md). */
static const char *const default_per_provider[][2] = {
    {"amazon-bedrock", "us.anthropic.claude-opus-5-5"},
    {"ant-ling", "Ring-2.6-1T"},
    {"anthropic", "claude-sonnet-5-5"},
    {"openai", "gpt-6.2-sol"},
    {"azure", "gpt-6.2-sol"},
    {"openai-codex", "gpt-6.2-sol"},
    {"radius", "balanced"},
    {"nvidia", "nvidia/nemotron-3.5-super-vl-120b-a12b"},
    {"deepseek", "deepseek-flash"},
    {"google", "gemini-4-argon"},
    {"google-vertex", "gemini-4-argon"},
    {"github-copilot", "gpt-6.1-sol"},
    {"openrouter", "deepseek/deepseek-v4.1-flash"},
    {"vercel-ai-gateway", "zai/glm-5.3"},
    {"xai", "grok-4.7"},
    {"groq", "openai/gpt-oss-120b"},
    {"cerebras", "gpt-oss-120b"},
    {"zai", "glm-5.3"},
    {"zai-coding-cn", "glm-5.3"},
    {"mistral", "devstral-medium-latest"},
    {"minimax", "MiniMax-M3"},
    {"minimax-cn", "MiniMax-M3"},
    {"moonshotai", "kimi-k2.6"},
    {"moonshotai-cn", "kimi-k2.7-code"},
    {"huggingface", "moonshotai/Kimi-K2.7-Code"},
    {"fireworks", "accounts/fireworks/models/kimi-k3"},
    {"together", "moonshotai/Kimi-K3"},
    {"baseten", "zai-org/GLM-5.3"},
    {"opencode", "kimi-k2.7-code"},
    {"opencode-go", "kimi-k3.1-pro"},
    {"kimi-coding", "kimi-for-coding"},
    {"meta", "muse-spark-1.3"},
    {"cloudflare-workers-ai", "@cf/moonshotai/kimi-k2.7-code"},
    {"cloudflare-ai-gateway", "workers-ai/@cf/moonshotai/kimi-k2.7-code"},
    {"qwen-token-plan", "qwen3.8-max"},
    {"qwen-token-plan-cn", "qwen3.8-max"},
    {"qwen-token-plan-individual", "qwen3.8-max"},
    {"qwen-token-plan-individual-cn", "qwen3.8-max"},
    {"xiaomi", "mimo-v2.6-pro"},
    {"xiaomi-token-plan-cn", "mimo-v2.6-pro"},
    {"xiaomi-token-plan-ams", "mimo-v2.6-pro"},
    {"xiaomi-token-plan-sgp", "mimo-v2.6-pro"},
};

typedef struct {
    sqlite3_stmt *id; /* json_extract(?1, '$.id') */
    char provider[64];
    int available;
    char *out;
    size_t cap;
} first_model;

static int first_available(void *ctx, const char *provider, const char *json) {
    first_model *f = ctx;
    if (strcmp(provider, f->provider) != 0) {
        (void)snprintf(f->provider, sizeof f->provider, "%s", provider);
        f->available = pic_model_available(provider);
    }
    if (!f->available) {
        return 0;
    }
    sqlite3_bind_text(f->id, 1, json, -1, SQLITE_STATIC);
    if (sqlite3_step(f->id) == SQLITE_ROW && sqlite3_column_text(f->id, 0)) {
        (void)snprintf(f->out, f->cap, "%s/%s", provider, (const char *)sqlite3_column_text(f->id, 0));
    }
    sqlite3_reset(f->id);
    return f->out[0] != '\0';
}

/* The model to start on, as Pi's findInitialModel picks it: the saved
 * default when its provider has a key; else Pi's default for the first
 * provider whose key worked, else one not known to fail, else any with a
 * key; else the first model with a key (catalog, then the models file);
 * else pic's own default, whose error then names the key. WHY says which,
 * in a few words ("OPENROUTER_API_KEY is set; anthropic's key was refused"). */
static void initial_model(char *out, size_t cap, char *why, size_t whycap) {
    char *def = setting("defaultModel");
    pic_model m;
    char err[PIC_ERR_CAP], how[160], what[64], skipped[200] = "";
    size_t best = (size_t)-1;
    int best_standing = KEY_NONE;
    why[0] = '\0';
    if (def && *def && pic_model_resolve(def, &m, err, sizeof err) == 0 && pic_model_available(m.provider)) {
        (void)snprintf(out, cap, "%s", def);
        char *last = setting("lastModel");
        const char *source = last && strcmp(last, def) == 0 ? "your last choice" : "your saved default";
        if (key_standing(m.provider, how, sizeof how, what, sizeof what, NULL) == KEY_FAILED) {
            (void)snprintf(why, whycap, "%s; its key %s last time", source, what);
        } else {
            (void)snprintf(why, whycap, "%s", source);
        }
        free(last);
        free(def);
        return;
    }
    free(def);
    for (size_t i = 0; i < sizeof default_per_provider / sizeof default_per_provider[0] && best_standing != KEY_WORKS; i++) {
        char *found;
        int standing = key_standing(default_per_provider[i][0], NULL, 0, what, sizeof what, NULL);
        if (standing <= best_standing || !(found = pic_catalog_find(default_per_provider[i][0], default_per_provider[i][1]))) {
            if (standing == KEY_FAILED && !skipped[0]) {
                (void)snprintf(skipped, sizeof skipped, "; %s's key %s", default_per_provider[i][0], what);
            }
            continue;
        }
        free(found);
        if (standing == KEY_FAILED && !skipped[0]) {
            (void)snprintf(skipped, sizeof skipped, "; %s's key %s", default_per_provider[i][0], what);
        }
        best = i;
        best_standing = standing;
    }
    if (best != (size_t)-1) {
        (void)snprintf(out, cap, "%s/%s", default_per_provider[best][0], default_per_provider[best][1]);
        (void)key_standing(default_per_provider[best][0], how, sizeof how, what, sizeof what, NULL);
        if (best_standing == KEY_FAILED) { /* every key failed: this one anyway, and said */
            (void)snprintf(why, whycap, "%s; its key %s last time", how, what);
        } else {
            (void)snprintf(why, whycap, "%s%s", how, skipped);
        }
        return;
    }
    {
        sqlite3 *db = NULL;
        first_model f;
        memset(&f, 0, sizeof f);
        out[0] = '\0';
        f.out = out;
        f.cap = cap;
        if (sqlite3_open(":memory:", &db) == SQLITE_OK &&
            sqlite3_prepare_v2(db, "SELECT json_extract(?1, '$.id') WHERE json_valid(?1)", -1, &f.id, NULL) == SQLITE_OK) {
            (void)pic_catalog_each(first_available, &f);
            f.provider[0] = '\0';
            if (!out[0]) {
                (void)pic_models_each_user(first_available, &f);
            }
        }
        sqlite3_finalize(f.id);
        sqlite3_close(db);
    }
    if (out[0]) {
        char *slash = strchr(out, '/');
        char provider[PIC_CRED_PROVIDER_CAP];
        (void)snprintf(provider, sizeof provider, "%.*s", slash ? (int)(slash - out) : 0, out);
        (void)key_standing(provider, how, sizeof how, what, sizeof what, NULL);
        (void)snprintf(why, whycap, "%s", how[0] ? how : "the first model with a key");
        return;
    }
    (void)snprintf(out, cap, "%s", default_model);
    (void)snprintf(why, whycap, "no key yet");
}

/* Why this run's model is the one it is (initial_model's words, or "from --model"). */
static char model_why[320];

/* MODEL as provider/id, when its provider has a key: 1, else 0. */
static int model_with_key(const char *model, char *out, size_t cap) {
    pic_model m;
    char err[PIC_ERR_CAP];
    if (pic_model_resolve(model, &m, err, sizeof err) != 0 || !pic_model_available(m.provider)) {
        return 0;
    }
    (void)snprintf(out, cap, "%s/%s", m.provider, m.id);
    return 1;
}

/* ask and -p: the model and why, on stderr, when pic chose it; nothing for
 * --model (the person named it), JSON or a terminal's child, and nothing when
 * its provider has no key (the request's own error says how to get one). */
static void model_notice(const char *model) {
    char name[256];
    if (json_events || main_commands || strcmp(model_why, "from --model") == 0 ||
        !model_with_key(model, name, sizeof name)) {
        return;
    }
    fprintf(stderr, "pic: model %s (%s; --model or pic models --default to change)\n", name, model_why);
}

/* --key: the provider MODEL resolves to uses that key for this run, or nothing runs. 0, or -1 said. */
static int apply_key_opt(const char *model) {
    pic_model km;
    char why[256];
    if (pic_model_resolve(model, &km, why, sizeof why) != 0) {
        fprintf(stderr, "pic: --key: %s\n", why);
        return -1;
    }
    if (!pic_cred_has(km.provider, key_opt, km.key_env, km.key_literal)) {
        if (strcmp(key_opt, "env") == 0) {
            fprintf(stderr, "pic: the key \"env\" is chosen for %s but %s is not set\n", km.provider,
                    km.key_env[0] ? km.key_env : "its variable");
        } else {
            fprintf(stderr, "pic: no key \"%s\" for %s (pic auth status lists its keys)\n", key_opt, km.provider);
        }
        return -1;
    }
    if (pic_cred_override(km.provider, key_opt) != 0) {
        fprintf(stderr, "pic: --key: cannot keep \"%s\" for %s\n", key_opt, km.provider);
        return -1;
    }
    return 0;
}

static const char *model_flag; /* --model, as given; NULL without one */
static long expiry_warn_days(void);

/* -p and ask: the key MODEL's request will use expires within keyExpiryWarnDays, or has: said once on
 * stderr (never in JSON or a terminal's child). The request still goes: a recorded date can be wrong. */
static void expiry_notice(const char *model) {
    pic_model m;
    pic_cred_used u;
    long long exp = 0, now = (long long)(pic_platform_get()->wall_ns() / 1000000), left;
    char src[16], err[PIC_ERR_CAP], day[16];
    time_t t;
    struct tm tm;
    if (json_events || main_commands || pic_model_resolve(model, &m, err, sizeof err) != 0) {
        return;
    }
    pic_cred_model(model);
    if (pic_cred_active(m.provider, m.key_env, m.key_literal, &u) != 0 || !pic_cred_expiry_of(u.name, &exp, src, sizeof src, NULL)) {
        return;
    }
    left = exp - now;
    if (left > expiry_warn_days() * 86400000LL) {
        return;
    }
    t = (time_t)(exp / 1000);
    (void)strftime(day, sizeof day, "%d %b", gmtime_r(&t, &tm));
    if (left <= 0) {
        fprintf(stderr, "pic: the key \"%s\" for %s expired %s (%s); pic auth status shows it, pic auth expires %s:%s DATE if the date is wrong\n",
                u.label, m.provider, day, src, m.provider, u.label);
    } else {
        long long d = (left + 86399999LL) / 86400000LL;
        fprintf(stderr, "pic: the key \"%s\" for %s expires in %lld day%s (%s, %s); pic auth status shows it\n", u.label, m.provider, d,
                d == 1 ? "" : "s", day, src);
    }
}

/* -p and ask going on with SESSION (NULL: a new conversation): with no --model, the conversation's
 * own model, key and thinking level, said on stderr; a model or key that cannot be had now stops
 * the run with one line naming it and the way on, never another model in its place. Then --key,
 * and the notice of a model pic chose. 0, or -1 said. */
static int resume_choice(pic_store *s, const char *session, const char **model) {
    static char own[200], level[16];
    char label[PIC_CRED_LABEL_CAP], why[400], named[PIC_CRED_LABEL_CAP + 16] = "";
    int found = model_flag || !session ? 0 : pic_session_choice(s, session, own, sizeof own, level, sizeof level, label, sizeof label);
    if (found < 0) {
        fprintf(stderr, "pic: %s\n", s->err);
        return -1;
    }
    if (found == 1) {
        pic_model m;
        char err[PIC_ERR_CAP];
        pic_cred_used inuse;
        int bad = pic_model_usable(own, key_opt ? NULL : label, why, sizeof why);
        if (bad != PIC_MODEL_USABLE) {
            fprintf(stderr, "pic: %s; %s\n", why,
                    bad == PIC_MODEL_KEY_GONE ? "pic auth status lists its keys, or --key LABEL goes on with another"
                    : bad == PIC_MODEL_NO_KEY ? "pic auth login adds one, or --model NAME goes on with another"
                                              : "--model NAME goes on with another");
            return -1;
        }
        *model = own;
        (void)snprintf(model_why, sizeof model_why, "this conversation's own");
        if (!thinking_opt && level[0]) {
            thinking_opt = level;
        }
        if (!key_opt && label[0] && pic_model_resolve(own, &m, err, sizeof err) == 0) {
            /* named when it is not the one the provider would use anyway */
            if (pic_cred_active(m.provider, m.key_env, m.key_literal, &inuse) != 0 || strcmp(inuse.label, label) != 0) {
                (void)snprintf(named, sizeof named, ", key \"%s\"", label);
            }
            if (pic_cred_override(m.provider, label) != 0) {
                fprintf(stderr, "pic: cannot keep the key \"%s\" for %s\n", label, m.provider);
                return -1;
            }
        }
    }
    if (key_opt && !model_flag && apply_key_opt(*model) != 0) {
        return -1;
    }
    if (found != 1) {
        model_notice(*model);
    } else if (!json_events && !main_commands) {
        fprintf(stderr, "pic: model %s%s (%s; --model to change)\n", *model, named, model_why);
    }
    expiry_notice(*model);
    return 0;
}

/* WORKSPACE/.pic/journal.sqlite, creating .pic if needed. */
static int default_db(const char *workspace, char *out, size_t cap) {
    char dir[PATH_MAX];
    if (snprintf(dir, sizeof dir, "%s/.pic", workspace) >= (int)sizeof dir ||
        snprintf(out, cap, "%s/journal.sqlite", dir) >= (int)cap) {
        return -1;
    }
    if (mkdir(dir, 0700) != 0 && errno != EEXIST) {
        return -1;
    }
    /* .pic ignores itself in git, and is added to a fossil or zit checkout's own ignore file, said once */
    {
        char say[1024];
        int first = pic_folder_seal(dir);
        if (pic_folder_vcs(dir, first, say, sizeof say)) {
            fprintf(stderr, "pic: %s\n", say);
        }
    }
    return 0;
}

/* pic trust [yes|no] | scoped-models [--clear | --set PATTERN...] | bug [--list | TEXT]:
 * the user-level state the terminal's /trust, /scoped-models and /bug keep
 * in ~/.pic/pic.sqlite. */
static int print_pattern(void *ctx, const char *pattern) {
    (void)ctx;
    puts(pattern);
    return 0;
}

static int print_bug(void *ctx, long long id, long long ms, const char *workspace, const char *description) {
    (void)ctx;
    printf("%lld\t%lld\t%s\t%s\n", id, ms, workspace, description);
    return 0;
}

/* The user's templates, and the workspace's when it is trusted. */
static int load_prompts(pic_prompts *p, const char *workspace) {
    return pic_prompts_load(p, workspace, pic_project_trusted(workspace));
}

/* The user's skills, and the workspace's when it is trusted. */
static int load_skills(pic_skills *s, const char *workspace, FILE *warn) {
    return pic_skills_load(s, workspace, pic_project_trusted(workspace), warn);
}

/* On stderr, once, what the skill listing's budget cuts for a model with WINDOW
 * tokens of context: nothing when it all fits. The terminal's children are
 * silent (the terminal shows it itself, as a notice). */
static void skills_budget_warning(const char *workspace, long window) {
    static int done;
    pic_skills skills;
    char *listing, *warning = NULL;
    if (done || main_commands) {
        return;
    }
    done = 1;
    if (load_skills(&skills, workspace, NULL) == 0) {
        listing = pic_skills_prompt(&skills, window, &warning);
        if (warning) {
            fprintf(stderr, "pic: %s\n", warning);
        }
        free(listing);
        free(warning);
        pic_skills_free(&skills);
    }
}

/* PROVIDER resolved as a provider pic knows into m: 0, or 1 with the error printed. */
static int known_provider(const char *provider, pic_model *m) {
    char err[256], name[128];
    if (pic_model_keyname(provider, m)) { /* not a model provider: the key web_search uses */
        return 0;
    }
    (void)snprintf(name, sizeof name, "%s/x", provider);
    if (pic_model_resolve(name, m, err, sizeof err) != 0 || strcmp(m->provider, provider) != 0) {
        fprintf(stderr, "pic: unknown provider %s (pic models --all lists them)\n", provider);
        return 1;
    }
    return 0;
}

/* known_provider for the commands about model requests (a routing rule, an import): a name that
 * only holds a key, as web_search's does, is refused. */
static int routable_provider(const char *provider, pic_model *m) {
    if (pic_model_keyname(provider, m)) {
        fprintf(stderr, "pic: %s is not a model provider: it holds the key web_search uses, with no models to route or import\n",
                provider);
        return 1;
    }
    return known_provider(provider, m);
}

/* A key typed with echo off after PROMPT on a terminal, else a line of stdin: its length, or
 * -1 with err. */
static long read_key(const char *prompt, char *key, size_t cap, char *err, size_t errcap) {
    long n;
    if (isatty(STDIN_FILENO)) {
        n = pic_tty_secret(prompt, key, cap, err, errcap);
    } else {
        /* read(2), not stdio: no copy of the key is left in a FILE buffer. */
        size_t got = 0;
        char c;
        ssize_t r;
        while (got < cap && ((r = read(STDIN_FILENO, &c, 1)) > 0 || (r < 0 && errno == EINTR))) {
            if (r < 0) {
                continue;
            }
            if (c == '\n') {
                break;
            }
            key[got++] = c;
        }
        c = 0;
        n = got < cap ? (long)got : -1;
        if (n < 0) {
            (void)snprintf(err, errcap, "the key is longer than %zu bytes", cap - 1);
        } else {
            while (n > 0 && (key[n - 1] == '\r' || key[n - 1] == ' ' || key[n - 1] == '\t')) {
                n--;
            }
            key[n] = '\0';
        }
    }
    return n;
}

/* The key from the terminal with echo off, or from stdin when it is not a
 * terminal, sealed into the credential store (asking for the store's
 * passphrase, or a new one the first time). Pi's `pi auth login PROVIDER
 * --api-key`. */
static int add_key(const char *provider, const char *label, const char *key, int use, int *changed, int *in_use, char *err,
                   size_t errcap);
static char *added_json(const char *provider, const char *label, int changed, int in_use);
static char *credentials_json(const char *only, int checked);
static int run_checks(const char *only, int active_only);
static void active_label(const pic_model *m, char *out, size_t cap);
static void json_text(FILE *out, const char *v);
/* --json on an auth command: one JSON object on stdout instead of the sentences. */
static int auth_json;
static void iso_ms(long long ms, char *out, size_t cap);
static int record_expiry(const pic_model *m, const char *label, const char *when, long long *ms, char *err, size_t errcap);
static int record_budget(const pic_model *m, const char *label, const char *spec, const char *period_opt, double *amount,
                         char *period, size_t period_cap, char *err, size_t errcap);

/* --expires WHEN on auth login and auth import, recorded once the key is stored. */
static const char *login_expires;
/* --force on login and auth login: a value that looks like a path or a web address is stored all the same. */
static int login_force;

/* A key just saved, asked of its provider at once: a refusal is said now, with the way to forget it,
 * instead of at the first request. The key stays saved. */
static void check_saved(const char *provider, const char *label) {
    char words[400];
    int v = pic_keyprobe_saved(provider, label, words, sizeof words);
    if (v == 1) {
        fprintf(stderr, "pic: %s It is saved all the same; pic auth logout %s%s%s forgets it.\n", words, provider,
                label ? ":" : "", label ? label : "");
    } else if (v == 2) {
        fprintf(stderr, "pic: %s It is saved.\n", words);
    }
}

static int key_login(const char *provider, const char *label, const pic_model *mp) {
    char key[2 * PIC_CRED_KEY_CAP], err[256], prompt[160];
    pic_model m = *mp;
    long n;
    int rc;
    if (label) {
        (void)snprintf(prompt, sizeof prompt, "API key \"%s\" for %s: ", label, provider);
    } else {
        (void)snprintf(prompt, sizeof prompt, "API key for %s: ", provider);
    }
    n = read_key(prompt, key, sizeof key, err, sizeof err);
    if (n < 0) {
        pic_cred_wipe(key, sizeof key);
        fprintf(stderr, "pic: %s\n", err);
        return 1;
    }
    if (n == 0 && !isatty(STDIN_FILENO)) {
        pic_cred_wipe(key, sizeof key);
        fputs("pic: the key is empty (pipe the key on stdin when not on a terminal)\n", stderr);
        return 1;
    }
    {
        char pasted[PIC_CRED_KEY_CAP + 64];
        (void)pic_cred_trim(key, pasted, sizeof pasted);
        if (!login_force && pic_cred_shape("the key", pasted, err, sizeof err) != 0) {
            pic_cred_wipe(key, sizeof key);
            pic_cred_wipe(pasted, sizeof pasted);
            fprintf(stderr, "pic: %s (--force saves it all the same)\n", err);
            return 1;
        }
        pic_cred_wipe(pasted, sizeof pasted);
    }
    if (auth_json) { /* the same key again changes nothing, and says so */
        int changed, in_use;
        char *json;
        long long ms;
        rc = add_key(provider, label, key, 0, &changed, &in_use, err, sizeof err);
        pic_cred_wipe(key, sizeof key);
        if (rc == 0 && login_expires && record_expiry(&m, label, login_expires, &ms, err, sizeof err) != 0) {
            rc = -1;
        }
        if (rc != 0 || !(json = added_json(provider, label, changed, in_use))) {
            fprintf(stderr, "pic: %s\n", rc ? err : "out of memory");
            return 1;
        }
        puts(json);
        free(json);
        return 0;
    }
    rc = pic_cred_login_as(provider, label, key, err, sizeof err);
    pic_cred_wipe(key, sizeof key);
    if (rc == 0 && login_expires) {
        long long ms;
        rc = record_expiry(&m, label, login_expires, &ms, err, sizeof err);
    }
    if (rc != 0) {
        fprintf(stderr, "pic: %s\n", err);
        return 1;
    }
    if (label) {
        pic_cred_used now;
        printf("Saved the API key \"%s\" for %s, sealed, in ~/.pic/pic.sqlite.\n", label, provider);
        if (pic_cred_active(provider, m.key_env, m.key_literal, &now) == 0 && strcmp(now.label, label) != 0) {
            printf("Requests use \"%s\"; pic auth use %s %s makes this one active.\n", now.label, provider, label);
        }
    } else {
        printf("Saved the API key for %s, sealed, in ~/.pic/pic.sqlite.\n", provider);
    }
    if (m.key_env[0] && getenv(m.key_env) && *getenv(m.key_env)) {
        printf("%s is also set; the stored key is used (pic auth use %s env picks the variable).\n", m.key_env, provider);
    }
    (void)fflush(stdout);
    check_saved(provider, label);
    return 0;
}

/* SIGTERM and SIGINT for the terminal interface's sign-in child: the wait
 * gives up, the callback listener is closed and the child exits. */
static void on_cancel(int sig) {
    (void)sig;
    pic_interrupted = 1;
    pic_interrupt_notify();
}

/* PROVIDER's subscription sign-in on this terminal (FLAGS: PIC_CRED_NO_BROWSER),
 * or through pipes for the terminal interface (PIC_CRED_PIPE). */
static int sign_in(const char *provider, const pic_model *m, int flags) {
    char err[512];
    if (flags & PIC_CRED_PIPE) {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_cancel; /* no SA_RESTART: blocked waits return */
        sigemptyset(&sa.sa_mask);
        (void)sigaction(SIGTERM, &sa, NULL);
        (void)sigaction(SIGINT, &sa, NULL);
    } else if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fprintf(stderr, "pic: signing in to %s needs a terminal (pic auth login %s --api-key reads a key from stdin)\n",
                provider, provider);
        return 1;
    }
    if (pic_cred_oauth_login(provider, flags, err, sizeof err) != 0) {
        fprintf(stderr, "pic: %s\n", err);
        return 1;
    }
    printf("Signed in to %s (%s). The sign-in is sealed in ~/.pic/pic.sqlite.\n", provider, pic_cred_oauth_label(provider));
    if (m->key_env[0] && getenv(m->key_env) && *getenv(m->key_env)) {
        printf("%s is also set; the sign-in is used (pic auth use %s env picks the variable).\n", m->key_env, provider);
    }
    return 0;
}

/* A key's label from --as: checked, or NULL with the error shown. */
static const char *as_label(const char *label) {
    char err[200];
    if (strcmp(label, "default") == 0) {
        return NULL;
    }
    if (pic_cred_label_check(label, err, sizeof err) != 0) {
        fprintf(stderr, "pic: --as: %s\n", err);
        return "";
    }
    return label;
}

/* pic login PROVIDER [--as LABEL]: on a terminal, a provider with a
 * subscription sign-in offers it beside an API key; otherwise the key. */
static int login_command(int argc, char **argv) {
    pic_model m;
    const char *label, *provider = argc >= 1 ? argv[0] : NULL, *as = NULL;
    if (argc >= 2 && strcmp(argv[argc - 1], "--force") == 0) {
        login_force = 1;
        argc--;
    }
    if (argc == 3 && strcmp(argv[1], "--as") == 0) {
        if ((as = as_label(argv[2])) && !*as) {
            return 2;
        }
    } else if (argc != 1) {
        fputs("usage: pic login PROVIDER [--as LABEL]\n", stderr);
        return 2;
    }
    if (known_provider(provider, &m) != 0) {
        return 1;
    }
    label = pic_cred_oauth_label(provider);
    if (label && !as && isatty(STDIN_FILENO) && isatty(STDOUT_FILENO)) {
        char answer[16], err[128];
        printf("How do you want to log in to %s?\n  1. %s\n  2. Paste an API key\n", provider, label);
        for (;;) {
            long n;
            printf("Select 1-2: ");
            (void)fflush(stdout);
            if (!fgets(answer, sizeof answer, stdin)) {
                return 1;
            }
            n = strtol(answer, NULL, 10);
            if (n == 1) {
                return sign_in(provider, &m, 0);
            }
            if (n == 2) {
                return key_login(provider, NULL, &m);
            }
            (void)snprintf(err, sizeof err, "Enter 1 or 2.");
            puts(err);
        }
    }
    return key_login(provider, as, &m);
}

/* pic auth login PROVIDER [--api-key] [--as LABEL] [--no-browser], as Pi's:
 * account sign-in unless --api-key asks for a key; a provider without one
 * takes a key. --as names an extra API key. */
static int auth_login(int argc, char **argv) {
    const char *provider = NULL, *as = NULL, *command = NULL;
    int api_key = 0, flags = 0, named = 0;
    pic_model m;
    for (int k = 0; k < argc; k++) {
        if (strcmp(argv[k], "--api-key") == 0) {
            api_key = 1;
        } else if (strcmp(argv[k], "--force") == 0) {
            login_force = 1;
        } else if (strcmp(argv[k], "--json") == 0) {
            auth_json = 1;
        } else if (strcmp(argv[k], "--expires") == 0 && k + 1 < argc) {
            login_expires = argv[++k];
        } else if (strcmp(argv[k], "--command") == 0 && k + 1 < argc) {
            command = argv[++k];
        } else if (strcmp(argv[k], "--no-browser") == 0) {
            flags |= PIC_CRED_NO_BROWSER;
        } else if (strcmp(argv[k], "--pipe") == 0) {
            flags |= PIC_CRED_PIPE;
        } else if (strcmp(argv[k], "--as") == 0 && k + 1 < argc) {
            named = 1;
            if ((as = as_label(argv[++k])) && !*as) {
                return 2;
            }
        } else if (argv[k][0] == '-' || provider) {
            provider = NULL;
            break;
        } else {
            provider = argv[k];
        }
    }
    if (!provider) {
        fputs("usage: pic auth login PROVIDER [--api-key] [--as LABEL] [--no-browser]\n", stderr);
        return 2;
    }
    if (api_key && (flags & PIC_CRED_NO_BROWSER)) {
        fputs("pic: --no-browser only applies to signing in; leave it out with --api-key\n", stderr);
        return 2;
    }
    if (known_provider(provider, &m) != 0) {
        return 1;
    }
    if (as && !api_key && pic_cred_oauth_label(provider)) {
        fprintf(stderr, "pic: --as names an API key: pic auth login %s --api-key --as %s\n", provider, as);
        return 2;
    }
    if (flags & PIC_CRED_PIPE && (api_key || named || !pic_cred_oauth_label(provider))) {
        fprintf(stderr, "pic: %s has no subscription sign-in\n", provider);
        return 1;
    }
    if (command) { /* a key from a command: the command is stored, sealed; no key is */
        char err[300];
        long long ms;
        if (pic_cred_login_command(provider, as, command, err, sizeof err) != 0 ||
            (login_expires && record_expiry(&m, as, login_expires, &ms, err, sizeof err) != 0)) {
            fprintf(stderr, "pic: %s\n", err);
            return 1;
        }
        if (auth_json) {
            fputs("{\"provider\":", stdout);
            json_text(stdout, provider);
            fputs(",\"label\":", stdout);
            json_text(stdout, as ? as : "default");
            puts(",\"kind\":\"command\",\"changed\":true}");
        } else {
            printf("Saved a key command as \"%s\" for %s, sealed; it runs when a request needs the key.\n", as ? as : "default",
                   provider);
        }
        return 0;
    }
    if (api_key || named || !pic_cred_oauth_label(provider)) {
        return key_login(provider, as, &m);
    }
    if (auth_json) {
        fputs("pic: --json stores an API key (--api-key); a sign-in is RPC's login\n", stderr);
        return 2;
    }
    return sign_in(provider, &m, flags);
}

/* pic logout PROVIDER[:LABEL]: the provider's own key or sign-in, or its key LABEL. */
static int logout_command(const char *name) {
    char provider[128], *colon;
    pic_cred_source was;
    int rc;
    (void)snprintf(provider, sizeof provider, "%s", name);
    if ((colon = strchr(provider, ':'))) {
        *colon = '\0';
        if (strcmp(colon + 1, "default") == 0) {
            name = provider;
            colon = NULL;
        }
    }
    was = colon ? PIC_CRED_STORED_KEY : pic_cred_stored(provider) ? pic_cred_source_of(provider, NULL, NULL) : PIC_CRED_NONE;
    rc = pic_cred_logout(name);
    if (rc < 0) {
        fputs("pic: cannot write ~/.pic/pic.sqlite\n", stderr);
        return 1;
    }
    if (auth_json) {
        fputs("{\"provider\":", stdout);
        json_text(stdout, provider);
        fputs(",\"label\":", stdout);
        json_text(stdout, colon ? colon + 1 : "default");
        printf(",\"removed\":%s}\n", rc ? "true" : "false");
        return 0;
    }
    if (colon) {
        printf(rc ? "Removed the API key \"%s\" for %s.\n" : "No key named \"%s\" is stored for %s.\n", colon + 1, provider);
        return 0;
    }
    printf(!rc ? "No stored credentials for %s. Environment variables and models.json config are unchanged.\n"
           : was == PIC_CRED_STORED_OAUTH
               ? "Removed the sign-in for %s. Environment variables and models.json config are unchanged.\n"
               : "Removed the stored API key for %s. Environment variables and models.json config are unchanged.\n",
           provider);
    return 0;
}

/* pic auth reset [--yes]: the way out of a forgotten passphrase. Forgets the master key and
 * every row sealed under it (cred.h, pic_cred_reset), after asking on the terminal; with no
 * terminal, only with --yes. */
static int reset_command(int argc, char **argv) {
    char err[256];
    if (argc > 1 || (argc == 1 && strcmp(argv[0], "--yes") != 0)) {
        return usage();
    }
    if (argc == 0) {
        FILE *tty = fopen("/dev/tty", "r+");
        char answer[16] = "";
        int yes;
        if (!tty) {
            fputs("pic: auth reset forgets every stored key, sign-in and paired phone; with no terminal to ask on, pass"
                  " --yes\n",
                  stderr);
            return 1;
        }
        fputs("Forget the credential store's passphrase and every key, sign-in and paired phone sealed under it?\n"
              "Settings, sessions and trust stay. [y/N] ",
              tty);
        (void)fflush(tty);
        yes = fgets(answer, sizeof answer, tty) && (answer[0] == 'y' || answer[0] == 'Y');
        (void)fclose(tty);
        if (!yes) {
            puts("Nothing was changed.");
            return 0;
        }
    }
    if (pic_cred_reset(err, sizeof err) != 0) {
        fprintf(stderr, "pic: %s\n", err);
        return 1;
    }
    puts("Forgot the credential store. `pic login PROVIDER` sets a new passphrase; phones pair again with"
         " `pic remote pair`.");
    return 0;
}

/* pic auth expires PROVIDER[:LABEL] WHEN [--json]: records when that key expires. */
static int expires_command(int argc, char **argv) {
    char provider[PIC_CRED_PROVIDER_CAP], err[300], iso[40] = "";
    const char *colon, *label = "default", *what = NULL, *when = NULL;
    pic_model m;
    long long ms = 0;
    for (int k = 0; k < argc; k++) {
        if (strcmp(argv[k], "--json") == 0) {
            auth_json = 1;
        } else if (!what) {
            what = argv[k];
        } else if (!when) {
            when = argv[k];
        } else {
            what = NULL;
            break;
        }
    }
    if (!what || !when) {
        fputs("usage: pic auth expires PROVIDER[:LABEL] DATE|30d|never [--json]\n", stderr);
        return 2;
    }
    colon = strchr(what, ':');
    (void)snprintf(provider, sizeof provider, "%.*s", colon ? (int)(colon - what) : (int)strlen(what), what);
    if (colon) {
        label = colon + 1;
    }
    if (known_provider(provider, &m) != 0) {
        return 1;
    }
    if (record_expiry(&m, label, when, &ms, err, sizeof err) != 0) {
        fprintf(stderr, "pic: %s\n", err);
        return 1;
    }
    if (ms) {
        iso_ms(ms, iso, sizeof iso);
    }
    if (auth_json) {
        fputs("{\"provider\":", stdout);
        json_text(stdout, provider);
        fputs(",\"label\":", stdout);
        json_text(stdout, label);
        if (ms) {
            printf(",\"expires_at\":\"%s\",\"expiry_source\":\"recorded\"}\n", iso);
        } else {
            puts(",\"expires_at\":null}");
        }
    } else if (ms) {
        printf("The key \"%s\" for %s expires %s (recorded).\n", label, provider, iso);
    } else {
        printf("No expiry is recorded for the key \"%s\" for %s.\n", label, provider);
    }
    return 0;
}

/* pic auth budget PROVIDER[:LABEL] AMOUNT [--period monthly|total] [--json]
 * (also accepts PROVIDER LABEL AMOUNT): records a local dollar spend cap for that key. */
static int budget_command(int argc, char **argv) {
    char provider[PIC_CRED_PROVIDER_CAP], err[300], period[16] = "monthly";
    const char *colon, *label = "default", *pos[3] = {NULL, NULL, NULL}, *period_opt = NULL;
    const char *what = NULL, *spec = NULL;
    int npos = 0;
    pic_model m;
    double amount = 0.0;
    for (int k = 0; k < argc; k++) {
        if (strcmp(argv[k], "--json") == 0) {
            auth_json = 1;
        } else if (strcmp(argv[k], "--period") == 0 && k + 1 < argc) {
            period_opt = argv[++k];
        } else if (argv[k][0] != '-' && npos < 3) {
            pos[npos++] = argv[k];
        } else {
            npos = 0;
            break;
        }
    }
    if (npos == 2) {
        what = pos[0];
        spec = pos[1];
    } else if (npos == 3 && !strchr(pos[0], ':')) {
        what = pos[0];
        label = pos[1];
        spec = pos[2];
    }
    if (!what || !spec) {
        fputs("usage: pic auth budget PROVIDER[:LABEL] AMOUNT|none [--period monthly|total] [--json]\n", stderr);
        return 2;
    }
    colon = strchr(what, ':');
    (void)snprintf(provider, sizeof provider, "%.*s", colon ? (int)(colon - what) : (int)strlen(what), what);
    if (colon) {
        label = colon + 1;
    }
    if (known_provider(provider, &m) != 0) {
        return 1;
    }
    if (record_budget(&m, label, spec, period_opt, &amount, period, sizeof period, err, sizeof err) != 0) {
        fprintf(stderr, "pic: %s\n", err);
        return 1;
    }
    if (auth_json) {
        fputs("{\"provider\":", stdout);
        json_text(stdout, provider);
        fputs(",\"label\":", stdout);
        json_text(stdout, label);
        if (amount > 0.0) {
            printf(",\"amount\":%.2f,\"period\":\"%s\"}\n", amount, period);
        } else {
            puts(",\"amount\":null}");
        }
    } else if (amount > 0.0) {
        printf("Recorded a $%.2f %s budget cap for the key \"%s\" for %s.\n", amount, period, label, provider);
    } else {
        printf("Cleared the budget cap for the key \"%s\" for %s.\n", label, provider);
    }
    return 0;
}

/* pic auth use PROVIDER LABEL --for PATTERN | PROVIDER --for PATTERN --clear: the rule that the models
 * PATTERN matches use PROVIDER's key LABEL, or none. */
static int rule_command(const char *provider, const char *label, const char *pattern) {
    pic_model m;
    char err[300];
    int rc;
    if (routable_provider(provider, &m) != 0) {
        return 1;
    }
    if ((rc = pic_cred_rule_set(provider, pattern, label, m.key_env, m.key_literal, err, sizeof err)) < 0) {
        fprintf(stderr, "pic: %s\n", err);
        return 1;
    }
    if (auth_json) {
        fputs("{\"pattern\":", stdout);
        json_text(stdout, pattern);
        fputs(",\"provider\":", stdout);
        json_text(stdout, provider);
        fputs(",\"label\":", stdout);
        if (label) {
            json_text(stdout, label);
        } else {
            fputs("null", stdout);
        }
        printf(",\"changed\":%s}\n", rc ? "true" : "false");
    } else if (label) {
        printf("Models matching %s use %s's key \"%s\".\n", pattern, provider, label);
    } else {
        printf(rc ? "Removed the rule for %s.\n" : "No rule for %s.\n", pattern);
    }
    return 0;
}

/* pic auth use PROVIDER LABEL: requests to PROVIDER use its key LABEL from now on. */
static int use_command(const char *provider, const char *label) {
    pic_model m;
    char err[256];
    char before[PIC_CRED_LABEL_CAP];
    if (routable_provider(provider, &m) != 0) {
        return 1;
    }
    active_label(&m, before, sizeof before);
    if (pic_cred_use(provider, label, m.key_env, m.key_literal, err, sizeof err) != 0) {
        fprintf(stderr, "pic: %s\n", err);
        return 1;
    }
    if (auth_json) {
        fputs("{\"provider\":", stdout);
        json_text(stdout, provider);
        fputs(",\"label\":", stdout);
        json_text(stdout, label);
        printf(",\"changed\":%s}\n", strcmp(before, label) != 0 ? "true" : "false");
        return 0;
    }
    printf("Requests to %s use the key \"%s\".\n", provider, label);
    return 0;
}

/* The provider whose variable VAR is, or whose variable VAR extends
 * (ANTHROPIC_API_KEY_2): the longest such. */
typedef struct {
    const char *var;
    char provider[64];
    size_t best;
} import_find;

static int import_match(void *ctx, const char *provider) {
    import_find *f = ctx;
    pic_model m;
    char err[256], name[128];
    size_t n;
    (void)snprintf(name, sizeof name, "%s/x", provider);
    if (pic_model_resolve(name, &m, err, sizeof err) != 0 || !m.key_env[0]) {
        return 0;
    }
    n = strlen(m.key_env);
    if (n > f->best && strncmp(f->var, m.key_env, n) == 0 && (f->var[n] == '\0' || f->var[n] == '_')) {
        (void)snprintf(f->provider, sizeof f->provider, "%s", provider);
        f->best = n;
    }
    return 0;
}

/* pic auth import VAR [PROVIDER] [--as LABEL]: seals the variable's value once. */
static int import_command(int argc, char **argv) {
    const char *var = NULL, *provider = NULL, *as = NULL, *value;
    char err[256], row[PIC_CRED_NAME_CAP];
    import_find f = {NULL, "", 0};
    pic_model m;
    int force = 0;
    size_t en;
    for (int k = 0; k < argc; k++) {
        if (strcmp(argv[k], "--force") == 0) {
            force = 1;
        } else if (strcmp(argv[k], "--expires") == 0 && k + 1 < argc) {
            login_expires = argv[++k];
        } else if (strcmp(argv[k], "--as") == 0 && k + 1 < argc) {
            if ((as = as_label(argv[++k])) && !*as) {
                return 2;
            }
        } else if (argv[k][0] == '-' || (var && provider)) {
            var = NULL;
            break;
        } else if (!var) {
            var = argv[k];
        } else {
            provider = argv[k];
        }
    }
    if (!var) {
        fputs("usage: pic auth import VAR [PROVIDER] [--as LABEL] [--force]\n", stderr);
        return 2;
    }
    if (!provider) {
        f.var = var;
        (void)pic_providers_each(import_match, &f);
        if (!f.provider[0]) {
            fprintf(stderr, "pic: no provider reads %s: name it (pic auth import %s PROVIDER)\n", var, var);
            return 2;
        }
        provider = f.provider;
    }
    if (routable_provider(provider, &m) != 0) {
        return 1;
    }
    /* A variable that is not the provider's own (or a variant: ANTHROPIC_API_KEY_2) is likely a mistake (PATH, a token for something else). */
    en = strlen(m.key_env);
    if (!force && (!en || strncmp(var, m.key_env, en) != 0 || (var[en] != '\0' && var[en] != '_'))) {
        fprintf(stderr, "pic: %s is not the variable %s reads (%s): add --force to seal it anyway\n", var, provider,
                en ? m.key_env : "none");
        return 2;
    }
    value = getenv(var);
    if (!value || !*value) {
        fprintf(stderr, "pic: %s is not set\n", var);
        return 1;
    }
    (void)snprintf(row, sizeof row, as ? "%s:%s" : "%s", provider, as ? as : "");
    if (pic_cred_stored(row)) {
        fprintf(stderr, as ? "pic: %s already has a key named \"%s\": pic auth logout %s:%s first\n"
                           : "pic: %s already has its own key%s: name this one with --as LABEL\n",
                provider, as ? as : "", provider, as ? as : "");
        return 1;
    }
    if (pic_cred_login_as(provider, as, value, err, sizeof err) != 0) {
        fprintf(stderr, "pic: %s\n", err);
        return 1;
    }
    if (login_expires) {
        long long ms;
        if (record_expiry(&m, as, login_expires, &ms, err, sizeof err) != 0) {
            fprintf(stderr, "pic: %s\n", err);
            return 1;
        }
    }
    printf("Sealed %s as the key \"%s\" for %s in ~/.pic/pic.sqlite; the variable can go.\n", var, as ? as : "default",
           provider);
    (void)fflush(stdout);
    check_saved(provider, as);
    return 0;
}

/* ---- pic auth status: every key of every provider, with what pic knows of it */

typedef struct {
    int n;
    int expiring, soon; /* --expiring DAYS (-1: not asked); the keys in use that expire within it */
    int stored_active; /* the provider's key in use is a stored one */
    long long now;
    int stored; /* stored credentials seen */
    const char *only; /* just this provider's keys; NULL: all */
    pic_cred_spend *spend;
    int nspend;
} status_ctx;

static int status_entry(void *ctx, const pic_cred_entry *e) {
    status_ctx *c = ctx;
    char label[48], how[64], state[420];
    pic_key_health h;
    const pic_cred_spend *sp = pic_cred_spend_find(c->spend, c->nspend, e->name);
    (void)snprintf(label, sizeof label, "%s%s", e->label, e->active ? "*" : "");
    if (strcmp(e->kind, "oauth") == 0) {
        const char *sign = pic_cred_oauth_label(e->provider);
        (void)snprintf(how, sizeof how, "%s", sign ? sign : "subscription sign-in");
    } else if (strcmp(e->kind, "env") == 0) {
        (void)snprintf(how, sizeof how, "%s", e->env);
    } else if (strcmp(e->kind, "file") == 0) {
        (void)snprintf(how, sizeof how, "models.json apiKey");
    } else {
        (void)snprintf(how, sizeof how, "API key");
    }
    (void)pic_cred_health_of(e->name, &h);
    if (!e->active && c->stored_active && (strcmp(e->kind, "env") == 0 || strcmp(e->kind, "file") == 0)) {
        (void)snprintf(state, sizeof state, "not used: a stored key wins");
    } else {
        pic_keyhealth_phrase(&h, c->now, state, sizeof state);
    }
    if (strcmp(e->kind, "command") == 0) {
        (void)snprintf(how, sizeof how, "command");
    }
    {
        long long exp = 0;
        char src[16], day[16];
        if (pic_cred_expiry_of(e->name, &exp, src, sizeof src, NULL)) {
            long long left = exp - c->now;
            time_t t = (time_t)(exp / 1000);
            struct tm tm;
            size_t used = strlen(state);
            (void)strftime(day, sizeof day, "%d %b", gmtime_r(&t, &tm));
            if (left <= 0) {
                (void)snprintf(state + used, sizeof state - used, " \xc2\xb7 expired %s (%s)", day, src);
            } else {
                (void)snprintf(state + used, sizeof state - used, " \xc2\xb7 expires in %lld day%s (%s, %s)",
                               (left + 86399999LL) / 86400000LL, left <= 86400000LL ? "" : "s", day, src);
            }
            if (c->expiring >= 0 && e->active && left <= (long long)c->expiring * 86400000LL) {
                c->soon++;
            }
        }
    }
    if (h.has_windows) {
        pic_quota_window wins[PIC_QUOTA_MAX_WINDOWS];
        int nw = pic_cred_windows_decode(h.windows_json, wins, PIC_QUOTA_MAX_WINDOWS);
        char wtxt[160] = "";
        if (nw > 0) {
            pic_keyhealth_windows_cli(wins, nw, c->now, wtxt, sizeof wtxt);
            if (wtxt[0]) {
                size_t used = strlen(state);
                char age[32] = "";
                if (wins[0].observed_ms > 0) {
                    pic_keyhealth_age_str(wins[0].observed_ms, c->now, age, sizeof age);
                }
                (void)snprintf(state + used, sizeof state - used, " \xc2\xb7 %s%s%s%s", wtxt, age[0] ? " (" : "", age,
                               age[0] ? ")" : "");
            }
        }
    }
    {
        double bamt = 0.0;
        char bper[16] = "";
        if (pic_cred_budget_of(e->name, &bamt, bper, sizeof bper)) {
            double spent = sp ? (strcmp(bper, "total") == 0 ? sp->cost_total : sp->cost_month) : 0.0;
            double rem = bamt - spent;
            size_t used = strlen(state);
            const char *tag = strcmp(bper, "total") == 0 ? "cap" : "mo cap";
            if (rem <= 0.0) {
                (void)snprintf(state + used, sizeof state - used, " \xc2\xb7 ! over $%.2f %s ($%.2f spent)", bamt, tag, spent);
            } else {
                (void)snprintf(state + used, sizeof state - used, " \xc2\xb7 $%.2f/$%.2f %s", rem, bamt, tag);
            }
        }
    }
    if (sp) {
        size_t used = strlen(state);
        if (sp->cost_30d >= 0.005) {
            (void)snprintf(state + used, sizeof state - used, " \xc2\xb7 $%.2f in pic (30d)", sp->cost_30d);
        } else if (sp->turns_7d > 0) {
            (void)snprintf(state + used, sizeof state - used, " \xc2\xb7 %lld turn%s (7d)", sp->turns_7d,
                           sp->turns_7d == 1 ? "" : "s");
        }
    }
    printf("%-12s %-10s %-22s %s\n", e->provider, label, how, state);
    c->n++;
    return 0;
}

static int status_provider(void *ctx, const char *provider) {
    status_ctx *c = ctx;
    pic_model m;
    char err[256], name[128];
    pic_cred_source src;
    if (c->only && strcmp(c->only, provider) != 0) {
        return 0;
    }
    (void)snprintf(name, sizeof name, "%s/x", provider);
    if (pic_model_resolve(name, &m, err, sizeof err) != 0) {
        return 0;
    }
    src = pic_cred_source_of(provider, m.key_env, m.key_literal);
    c->stored_active = src == PIC_CRED_STORED_KEY || src == PIC_CRED_STORED_OAUTH;
    (void)pic_cred_entries(provider, m.key_env, m.key_literal, status_entry, c);
    if (src == PIC_CRED_NONE && pic_cred_stored(provider) == 0) {
        char why[200];
        pic_cred_describe(provider, m.key_env, m.key_literal, why, sizeof why);
        if (strcmp(why, "none") != 0) { /* a chosen key it does not have */
            printf("%-12s %-10s %-22s %s\n", provider, "-", "", why);
        }
    }
    return 0;
}

/* Formats an OAuth grant renewal due timestamp relative to NOW_MS. */
static void status_due_str(long long due_ms, long long now_ms, char *out, size_t cap) {
    long long diff;
    if (!out || !cap) {
        return;
    }
    out[0] = '\0';
    if (due_ms <= 0) {
        return;
    }
    diff = due_ms - now_ms;
    if (diff <= 0) {
        (void)snprintf(out, cap, "! renewal overdue");
    } else if (diff < 3600000LL) {
        long long m = (diff + 59999LL) / 60000LL;
        (void)snprintf(out, cap, "due in %lldm", m < 1 ? 1 : m);
    } else if (diff < 86400000LL) {
        long long mins = (diff + 59999LL) / 60000LL;
        (void)snprintf(out, cap, "due in %lldh %lldm", mins / 60, mins % 60);
    } else {
        (void)snprintf(out, cap, "due in %lldd", (diff + 43200000LL) / 86400000LL);
    }
}

static void status_appendf(char *buf, size_t cap, size_t *pos, const char *fmt, ...) {
    va_list ap;
    int n;
    if (!buf || !cap || *pos + 1 >= cap) {
        return;
    }
    va_start(ap, fmt);
    n = vsnprintf(buf + *pos, cap - *pos, fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t avail = cap - 1 - *pos;
        *pos += (size_t)n < avail ? (size_t)n : avail;
    }
}

static const char *status_col_str(sqlite3_stmt *q, int col) {
    const char *s = (const char *)sqlite3_column_text(q, col);
    return s ? s : "";
}

static void status_valet(status_ctx *c, const pic_endpoint *e, int is_basic, const char *user, const pic_key_health *eh) {
    sqlite3 *db = NULL;
    sqlite3_stmt *q = NULL;
    char head[512] = "", age[32] = "";
    size_t pos = 0;
    int reachable = 1, ledger_valid = 1, lschema = 0, needs_attn = 0;
    char maint[40] = "", err_msg[200] = "";
    if (!e->status_json || sqlite3_open(":memory:", &db) != SQLITE_OK) {
        sqlite3_close(db);
        return;
    }
    if (sqlite3_prepare_v2(
            db,
            "SELECT iif(coalesce(json_extract(?1, '$.reachable'), 1), 1, 0),"
            " coalesce(json_extract(?1, '$.error'), ''),"
            " iif(coalesce(json_extract(?1, '$.ledger.valid'), 1), 1, 0),"
            " coalesce(json_extract(?1, '$.ledger.schema'), 0),"
            " coalesce(json_extract(?1, '$.ledger.maintenance'), ''),"
            " coalesce(json_extract(?1, '$.ledger.needs_attention'), 0)"
            " WHERE json_valid(?1)",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, e->status_json, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            reachable = sqlite3_column_int(q, 0);
            pic_endpoint_sanitize(status_col_str(q, 1), err_msg, sizeof err_msg, 160);
            ledger_valid = sqlite3_column_int(q, 2);
            lschema = sqlite3_column_int(q, 3);
            pic_endpoint_sanitize(status_col_str(q, 4), maint, sizeof maint, 32);
            needs_attn = sqlite3_column_int(q, 5);
        }
    }
    sqlite3_finalize(q);
    q = NULL;
    if (e->status_ms > 0) {
        pic_keyhealth_age_str(e->status_ms, c->now, age, sizeof age);
    }
    if (!reachable) {
        status_appendf(head, sizeof head, &pos, "! Valet not running");
        if (err_msg[0]) {
            status_appendf(head, sizeof head, &pos, " (%s)", err_msg);
        }
    } else {
        int maint_bad = maint[0] && (strcmp(maint, "stale") == 0 || strcmp(maint, "missing") == 0);
        status_appendf(head, sizeof head, &pos, "%s%s", ledger_valid ? "valid" : "! ledger invalid", lschema ? " " : "");
        if (lschema) {
            status_appendf(head, sizeof head, &pos, "s%d", lschema);
        }
        if (maint[0]) {
            status_appendf(head, sizeof head, &pos, " \xc2\xb7 %smaint %s", maint_bad ? "! " : "", maint);
        }
        if (needs_attn > 0) {
            status_appendf(head, sizeof head, &pos, " \xc2\xb7 ! %d need attention", needs_attn);
        }
    }
    if (is_basic && user && *user) {
        status_appendf(head, sizeof head, &pos, " \xc2\xb7 user %s, password set", user);
    }
    if (eh && eh->has_windows) {
        pic_quota_window wins[PIC_QUOTA_MAX_WINDOWS];
        int nw = pic_cred_windows_decode(eh->windows_json, wins, PIC_QUOTA_MAX_WINDOWS);
        char wtxt[180] = "";
        int exh = 0;
        if (nw > 0) {
            pic_keyhealth_windows_inline(wins, nw, c->now, &exh, wtxt, sizeof wtxt);
            if (wtxt[0]) {
                status_appendf(head, sizeof head, &pos, " \xc2\xb7 %s%s", exh ? "! " : "", wtxt);
            }
        }
    }
    if (age[0]) {
        status_appendf(head, sizeof head, &pos, " (%s)", age);
    }
    printf("%-12s %-10s %-22s %s\n", e->name, "default", "via Valet", head);
    if (sqlite3_prepare_v2(
            db,
            "SELECT coalesce(json_extract(g.value, '$.alias'), ''),"
            " coalesce(json_extract(g.value, '$.provider'), ''),"
            " coalesce(json_extract(g.value, '$.kind'), ''),"
            " coalesce((SELECT group_concat(a.value, ', ') FROM json_each(CASE json_type(g.value, '$.apis')"
            "   WHEN 'array' THEN json_extract(g.value, '$.apis') ELSE '[]' END) a WHERE a.type = 'text'), ''),"
            " iif(coalesce(json_extract(g.value, '$.enabled'), 1), 1, 0),"
            " iif(coalesce(json_extract(g.value, '$.retired'), 0), 1, 0),"
            " iif(coalesce(json_extract(g.value, '$.quarantined'), 0), 1, 0),"
            " coalesce(json_extract(g.value, '$.due_ms'), 0),"
            " coalesce(json_extract(g.value, '$.last_outcome'), ''),"
            " coalesce((SELECT group_concat(n.value, ', ') FROM json_each(CASE json_type(g.value, '$.notices')"
            "   WHEN 'array' THEN json_extract(g.value, '$.notices') ELSE '[]' END) n WHERE n.type = 'text'), ''),"
            " coalesce(json_extract(g.value, '$.windows'), '[]')"
            " FROM json_each(?1, '$.grants') g WHERE json_valid(?1) AND g.type = 'object'",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, e->status_json, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW) {
            char alias[72], prov[56], kind[40], apis[160], outcome[72], notices[200];
            int enabled = sqlite3_column_int(q, 4);
            int retired = sqlite3_column_int(q, 5);
            int quar = sqlite3_column_int(q, 6);
            long long due_ms = sqlite3_column_int64(q, 7);
            const char *wjson = status_col_str(q, 10);
            char col2[64], detail[640] = "", due[48] = "", win_in[220] = "";
            pic_quota_window wins[PIC_QUOTA_MAX_WINDOWS];
            int nw = pic_cred_windows_decode(wjson, wins, PIC_QUOTA_MAX_WINDOWS);
            int exh = 0;
            size_t dpos = 0;
            pic_endpoint_sanitize(status_col_str(q, 0), alias, sizeof alias, 64);
            pic_endpoint_sanitize(status_col_str(q, 1), prov, sizeof prov, 48);
            pic_endpoint_sanitize(status_col_str(q, 2), kind, sizeof kind, 32);
            pic_endpoint_sanitize(status_col_str(q, 3), apis, sizeof apis, 150);
            pic_endpoint_sanitize(status_col_str(q, 8), outcome, sizeof outcome, 64);
            pic_endpoint_sanitize(status_col_str(q, 9), notices, sizeof notices, 180);
            (void)snprintf(col2, sizeof col2, "%s%s%s%s", prov[0] ? prov : "-", kind[0] ? " (" : "",
                           kind[0] ? kind : "", kind[0] ? ")" : "");
            if (quar) {
                status_appendf(detail, sizeof detail, &dpos, "%s! quarantined", dpos ? " \xc2\xb7 " : "");
            }
            if (retired) {
                status_appendf(detail, sizeof detail, &dpos, "%s! retired", dpos ? " \xc2\xb7 " : "");
            }
            if (!enabled) {
                status_appendf(detail, sizeof detail, &dpos, "%s! disabled", dpos ? " \xc2\xb7 " : "");
            }
            if (notices[0]) {
                status_appendf(detail, sizeof detail, &dpos, "%s! %s", dpos ? " \xc2\xb7 " : "", notices);
            }
            if (nw > 0) {
                pic_keyhealth_windows_inline(wins, nw, c->now, &exh, win_in, sizeof win_in);
                if (win_in[0]) {
                    status_appendf(detail, sizeof detail, &dpos, "%s%s%s", dpos ? " \xc2\xb7 " : "", exh ? "! " : "", win_in);
                }
            }
            if (due_ms > 0) {
                status_due_str(due_ms, c->now, due, sizeof due);
                if (due[0]) {
                    status_appendf(detail, sizeof detail, &dpos, "%s%s", dpos ? " \xc2\xb7 " : "", due);
                }
            }
            if (apis[0]) {
                status_appendf(detail, sizeof detail, &dpos, "%s[%s]", dpos ? " \xc2\xb7 " : "", apis);
            }
            if (outcome[0] && strcmp(outcome, "ok") != 0) {
                status_appendf(detail, sizeof detail, &dpos, "%s! last: %s", dpos ? " \xc2\xb7 " : "", outcome);
            } else if (dpos == 0) {
                status_appendf(detail, sizeof detail, &dpos, "ok");
            }
            printf("  %-22s %-20s %s\n", alias[0] ? alias : "-", col2, detail);
        }
    }
    sqlite3_finalize(q);
    sqlite3_close(db);
    c->n++;
    c->stored++;
}

static void status_cliproxy(status_ctx *c, const pic_endpoint *e) {
    sqlite3 *db = NULL;
    sqlite3_stmt *q = NULL;
    int reachable = 1, total = 0, active = 0, degraded = 0;
    char err_msg[200] = "", head[400] = "", age[32] = "";
    size_t pos = 0;
    if (!e->status_json || sqlite3_open(":memory:", &db) != SQLITE_OK) {
        sqlite3_close(db);
        return;
    }
    if (sqlite3_prepare_v2(
            db,
            "SELECT iif(coalesce(json_extract(?1, '$.reachable'), 1), 1, 0),"
            " coalesce(json_extract(?1, '$.error'), ''),"
            " coalesce((SELECT count(*) FROM json_each(?1, '$.accounts') a WHERE a.type = 'object'), 0),"
            " coalesce((SELECT count(*) FROM json_each(?1, '$.accounts') a WHERE a.type = 'object'"
            "   AND NOT coalesce(json_extract(a.value, '$.disabled'), 0)"
            "   AND NOT coalesce(json_extract(a.value, '$.unavailable'), 0)"
            "   AND coalesce(json_extract(a.value, '$.status'), 'active') IN ('active', 'ok', 'valid', '')), 0)"
            " WHERE json_valid(?1)",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, e->status_json, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            reachable = sqlite3_column_int(q, 0);
            pic_endpoint_sanitize(status_col_str(q, 1), err_msg, sizeof err_msg, 160);
            total = sqlite3_column_int(q, 2);
            active = sqlite3_column_int(q, 3);
            degraded = total - active;
        }
    }
    sqlite3_finalize(q);
    q = NULL;
    if (e->status_ms > 0) {
        pic_keyhealth_age_str(e->status_ms, c->now, age, sizeof age);
    }
    if (!reachable) {
        status_appendf(head, sizeof head, &pos, "! CLIProxyAPI not running");
        if (err_msg[0]) {
            status_appendf(head, sizeof head, &pos, " (%s)", err_msg);
        }
    } else {
        status_appendf(head, sizeof head, &pos, "%d active / %d total", active, total);
        if (degraded > 0) {
            status_appendf(head, sizeof head, &pos, " \xc2\xb7 ! %d degraded", degraded);
        }
    }
    if (age[0]) {
        status_appendf(head, sizeof head, &pos, " (%s)", age);
    }
    printf("%-12s %-10s %-22s %s\n", e->name, "mgmt", "CLIProxyAPI", head);
    if (sqlite3_prepare_v2(
            db,
            "SELECT coalesce(json_extract(a.value, '$.label'), json_extract(a.value, '$.provider'), '-'),"
            " coalesce(json_extract(a.value, '$.provider'), 'unknown'),"
            " coalesce(json_extract(a.value, '$.type'), ''),"
            " coalesce(json_extract(a.value, '$.status'), ''),"
            " iif(coalesce(json_extract(a.value, '$.disabled'), 0), 1, 0),"
            " iif(coalesce(json_extract(a.value, '$.unavailable'), 0), 1, 0)"
            " FROM json_each(?1, '$.accounts') a WHERE json_valid(?1) AND a.type = 'object'",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, e->status_json, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW) {
            char lab[64], prov[64], type[64], st[40], pt[64], st_str[128];
            int disabled = sqlite3_column_int(q, 4);
            int unavail = sqlite3_column_int(q, 5);
            pic_endpoint_sanitize(status_col_str(q, 0), lab, sizeof lab, 48);
            pic_endpoint_sanitize(status_col_str(q, 1), prov, sizeof prov, 48);
            pic_endpoint_sanitize(status_col_str(q, 2), type, sizeof type, 48);
            pic_endpoint_sanitize(status_col_str(q, 3), st, sizeof st, 32);
            if (!prov[0]) {
                (void)snprintf(prov, sizeof prov, "unknown");
            }
            if (!lab[0]) {
                (void)snprintf(lab, sizeof lab, "%s", prov);
            }
            if (type[0] && strcmp(type, prov) != 0) {
                (void)snprintf(pt, sizeof pt, "%s (%s)", prov, type);
            } else {
                (void)snprintf(pt, sizeof pt, "%s", prov);
            }
            if (disabled && unavail) {
                (void)snprintf(st_str, sizeof st_str, "! disabled \xc2\xb7 unavailable");
            } else if (disabled) {
                (void)snprintf(st_str, sizeof st_str, "! disabled");
            } else if (unavail) {
                (void)snprintf(st_str, sizeof st_str, "! %s \xc2\xb7 unavailable",
                               st[0] && strcmp(st, "active") != 0 ? st : "error");
            } else if (st[0] && strcmp(st, "active") != 0 && strcmp(st, "ok") != 0 && strcmp(st, "valid") != 0) {
                (void)snprintf(st_str, sizeof st_str, "! %s", st);
            } else {
                (void)snprintf(st_str, sizeof st_str, "active");
            }
            printf("  %-22s %-20s %s\n", lab, pt, st_str);
        }
    }
    sqlite3_finalize(q);
    sqlite3_close(db);
    c->n++;
    c->stored++;
}

static int status_endpoint(void *ctx, const pic_endpoint *e) {
    status_ctx *c = ctx;
    char user[PIC_CRED_KEY_CAP] = "";
    int is_basic = pic_endpoint_basic_user(e->name, user, sizeof user);
    int has_key = pic_cred_stored(e->name);
    pic_key_health eh;
    if (c->only && strcmp(c->only, e->name) != 0) {
        return 0;
    }
    (void)pic_cred_health_of(e->name, &eh);
    if (e->mgmt_kind && strcmp(e->mgmt_kind, "valet") == 0 && e->status_json) {
        status_valet(c, e, is_basic, user, &eh);
        return 0;
    }
    if (e->mgmt_kind && strcmp(e->mgmt_kind, "cliproxy") == 0 && e->status_json) {
        status_cliproxy(c, e);
        return 0;
    }
    if (!has_key && !eh.has_windows && eh.state == PIC_KEY_UNKNOWN && !c->only) {
        return 0;
    }
    {
        char state[420] = "", wtxt[180] = "";
        size_t pos = 0;
        const char *how = is_basic ? "HTTP Basic" : has_key ? "API key" : "endpoint";
        if (is_basic) {
            status_appendf(state, sizeof state, &pos, "user %s, password set", user);
        } else if (eh.state != PIC_KEY_UNKNOWN) {
            pic_keyhealth_phrase(&eh, c->now, state, sizeof state);
            pos = strlen(state);
        } else if (has_key) {
            status_appendf(state, sizeof state, &pos, "not checked yet");
        }
        if (eh.has_windows) {
            pic_quota_window wins[PIC_QUOTA_MAX_WINDOWS];
            int nw = pic_cred_windows_decode(eh.windows_json, wins, PIC_QUOTA_MAX_WINDOWS);
            if (nw > 0) {
                pic_keyhealth_windows_cli(wins, nw, c->now, wtxt, sizeof wtxt);
                if (wtxt[0]) {
                    status_appendf(state, sizeof state, &pos, "%s%s", pos ? " \xc2\xb7 " : "", wtxt);
                }
            }
        }
        printf("%-12s %-10s %-22s %s\n", e->name, "default", how, state[0] ? state : "no key");
        c->n++;
        if (has_key) {
            c->stored++;
        }
    }
    return 0;
}

/* Stored rows of providers pic does not know (a provider gone from the
 * catalog): listed too, so they can be removed. */
static int status_orphan(void *ctx, const char *name, const char *kind, long long created_ms, long long used_ms) {
    status_ctx *c = ctx;
    char provider[128], probe[160], err[256], ep_url[PIC_ENDPOINT_URL_CAP];
    pic_model m;
    (void)kind;
    (void)created_ms;
    (void)used_ms;
    c->stored++;
    (void)snprintf(provider, sizeof provider, "%.*s", (int)strcspn(name, ":"), name);
    if (c->only && strcmp(c->only, provider) != 0) {
        return 0;
    }
    if (pic_endpoint_url(provider, ep_url, sizeof ep_url)) {
        return 0; /* listed by status_endpoint */
    }
    (void)snprintf(probe, sizeof probe, "%s/x", provider);
    if (pic_model_keyname(provider, &m)) {
        printf("%-12s %-10s %-22s %s\n", provider, strchr(name, ':') ? strchr(name, ':') + 1 : "default", "API key",
               "Brave Search (web_search)");
        c->n++;
    } else if (pic_model_resolve(probe, &m, err, sizeof err) != 0 || strcmp(m.provider, provider) != 0) {
        printf("%-12s %-10s %-22s %s\n", provider, strchr(name, ':') ? strchr(name, ':') + 1 : "default", "API key",
               "unknown provider");
        c->n++;
    }
    return 0;
}

typedef struct {
    long long by; /* expiring before this (ms) */
    int n;
} soon_ctx;

static int soon_entry(void *ctx, const pic_cred_entry *e) {
    soon_ctx *c = ctx;
    long long exp = 0;
    char src[16];
    c->n += e->active && pic_cred_expiry_of(e->name, &exp, src, sizeof src, NULL) && exp <= c->by;
    return 0;
}

static int soon_provider(void *ctx, const char *provider) {
    pic_model m;
    char probe[128], err[256];
    (void)snprintf(probe, sizeof probe, "%s/x", provider);
    if (pic_model_resolve(probe, &m, err, sizeof err) == 0 && strcmp(m.provider, provider) == 0) {
        (void)pic_cred_entries(provider, m.key_env, m.key_literal, soon_entry, ctx);
    }
    return 0;
}

/* How many keys in use (ONLY's, or every provider's) expire within DAYS. */
static int keys_expiring(const char *only, int days) {
    soon_ctx c = {(long long)(pic_platform_get()->wall_ns() / 1000000) + (long long)days * 86400000LL, 0};
    if (only) {
        (void)soon_provider(&c, only);
    } else {
        (void)pic_providers_each(soon_provider, &c);
    }
    return c.n;
}

/* pic auth status [--check | --refresh] [--active] [PROVIDER]: the table of keys; with --check
 * every key is first asked its provider's free check, with --refresh only those not checked in
 * ten minutes, and without ever asking for the passphrase (what the terminal interface runs). */
static int auth_status(int argc, char **argv) {
    status_ctx c = {0, -1, 0, 0, (long long)(pic_platform_get()->wall_ns() / 1000000), 0, NULL, NULL, 0};
    pic_keyprobe_opts probe;
    int check = 0;
    memset(&probe, 0, sizeof probe);
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--check") == 0) {
            check = probe.force = 1;
        } else if (strcmp(argv[i], "--refresh") == 0) {
            check = probe.no_prompt = 1;
        } else if (strcmp(argv[i], "--active") == 0) {
            probe.active_only = 1;
        } else if (strcmp(argv[i], "--json") == 0) {
            auth_json = 1;
        } else if (strcmp(argv[i], "--expiring") == 0 && i + 1 < argc) {
            c.expiring = (int)strtol(argv[++i], NULL, 10);
        } else if (argv[i][0] != '-' && !c.only) {
            char *colon = strchr(argv[i], ':'); /* PROVIDER:LABEL checks that one key */
            if (colon) {
                *colon = '\0';
                probe.label = colon + 1;
            }
            c.only = probe.provider = argv[i];
        } else {
            fprintf(stderr, "pic: auth status [--check | --refresh] [--active] [PROVIDER[:LABEL]]: unknown argument %s\n", argv[i]);
            return 2;
        }
    }
    if (probe.active_only && !check) {
        fputs("pic: --active needs --check or --refresh\n", stderr);
        return 2;
    }
    if (!pic_userdb(NULL, 0)) {
        fputs("pic: cannot read ~/.pic/pic.sqlite\n", stderr);
        return 1;
    }
    if (auth_json) { /* get_credentials's answer, or check_credentials's with --check */
        int n = check ? (probe.force ? run_checks(c.only, probe.active_only) : pic_keyprobe(&probe)) : -1;
        char *json;
        if (check && n < 0) {
            fputs("pic: cannot read ~/.pic/pic.sqlite\n", stderr);
            return 1;
        }
        if (!(json = credentials_json(c.only, n))) {
            fputs("pic: out of memory\n", stderr);
            return 1;
        }
        puts(json);
        free(json);
        return c.expiring >= 0 && keys_expiring(c.only, c.expiring) > 0 ? 1 : 0; /* --expiring: 1 when one does */
    }
    if (check && probe.force && pic_offline()) {
        fputs("pic: offline is on, so no key was checked (pic settings --unset offline)\n", stderr);
    }
    if (check && pic_keyprobe(&probe) < 0) {
        fputs("pic: cannot read ~/.pic/pic.sqlite\n", stderr);
        return 1;
    }
    c.now = (long long)(pic_platform_get()->wall_ns() / 1000000);
    c.nspend = pic_cred_spend_all(c.now, &c.spend);
    if (c.nspend < 0) {
        c.nspend = 0;
    }
    (void)pic_providers_each(status_provider, &c);
    free(c.spend);
    c.spend = NULL;
    c.nspend = 0;
    c.stored = 0;
    (void)pic_endpoints_each(status_endpoint, &c);
    (void)pic_cred_each(status_orphan, &c);
    if (c.stored == 0) {
        puts("No stored credentials (pic auth login PROVIDER signs in or stores a key).");
    }
    { /* the rules: a model family to a key */
        pic_cred_rule *rules = NULL;
        int n = pic_cred_rules(&rules);
        for (int i = 0; i < n; i++) {
            if (!c.only || (strncmp(rules[i].pattern, c.only, strlen(c.only)) == 0 && rules[i].pattern[strlen(c.only)] == '/')) {
                printf("rule %-36s uses \"%s\"\n", rules[i].pattern, rules[i].label);
            }
        }
        free(rules);
    }
    return c.soon > 0 ? 1 : 0; /* --expiring DAYS: 1 when a key in use expires within it */
}

typedef struct {
    sqlite3_str *t;
    int n;
} main_keys_json_ctx;

static int print_key_json(void *ctx, const char *name, const char *kind, long long created_ms, long long used_ms) {
    main_keys_json_ctx *k = ctx;
    (void)kind;
    sqlite3_str_appendall(k->t, k->n ? ",{\"name\":" : "{\"name\":");
    pic_rpc_quote(k->t, name);
    sqlite3_str_appendf(k->t, ",\"addedMs\":%lld,\"usedMs\":", created_ms);
    if (used_ms) {
        sqlite3_str_appendf(k->t, "%lld}", used_ms);
    } else {
        sqlite3_str_appendall(k->t, "null}");
    }
    k->n++;
    return 0;
}

static int print_key(void *ctx, const char *name, const char *kind, long long created_ms, long long used_ms) {
    char added[32], used[32];
    time_t t = (time_t)(created_ms / 1000);
    struct tm tm;
    int *n = ctx;
    (void)kind;
    (void)strftime(added, sizeof added, "%Y-%m-%d %H:%M", localtime_r(&t, &tm));
    t = (time_t)(used_ms / 1000);
    if (used_ms) {
        (void)strftime(used, sizeof used, "%Y-%m-%d %H:%M", localtime_r(&t, &tm));
    }
    printf("%-20s added %s  %s%s\n", name, added, used_ms ? "last used " : "never used", used_ms ? used : "");
    (*n)++;
    return 0;
}

/* pic auth rekey keychain|file|passphrase: moves the store's key, resealing every row. */
static int rekey_command(const char *target) {
    char err[512] = "", source[32] = "";
    int skipped = 0, rc;
    if (!*target || strspn(target, "abcdefghijklmnopqrstuvwxyz0123456789-") != strlen(target)) {
        fputs("usage: pic auth rekey keychain|file|passphrase\n", stderr); /* the platform names its sources */
        return 2;
    }
    pic_cred_offer_register(NULL); /* the passphrase typed here is the one being moved off */
    rc = pic_cred_rekey(target, source, sizeof source, &skipped, err, sizeof err);
    if (rc < 0) {
        fprintf(stderr, "pic: %s\n", err);
        return 1;
    }
    if (strcmp(source, "passphrase") == 0) {
        puts(rc == 2 ? "The credential store's key already comes from a passphrase."
                     : "The credential store's key now comes from a passphrase, asked when a stored key is needed.");
    } else {
        printf(rc == 2 ? "The credential store's key is already in %s.\n" : "The credential store's key is now in %s.\n",
               pic_host_where(source));
    }
    if (skipped) {
        printf("%d sealed row%s did not open under the old key either and %s left as %s.\n", skipped, skipped == 1 ? "" : "s",
               skipped == 1 ? "was" : "were", skipped == 1 ? "it was" : "they were");
    }
    return 0;
}

/* Right after a passphrase typed at the terminal opened the store: asked once, a no remembered. */
static void offer_keeper(void) {
    char prompt[200], yn[16] = "", err[512] = "", source[32] = "";
    int skipped = 0;
    long n;
    (void)snprintf(prompt, sizeof prompt, "Stop asking for this passphrase? pic can keep the key in %s. [y/N] ",
                   pic_host_where(NULL));
    n = pic_tty_answer(prompt, yn, sizeof yn);
    if (n < 0) {
        return; /* no terminal after all: asked another time */
    }
    pic_cred_offer_answer(yn[0] == 'y' || yn[0] == 'Y');
    if (yn[0] != 'y' && yn[0] != 'Y') {
        return;
    }
    if (pic_cred_rekey(NULL, source, sizeof source, &skipped, err, sizeof err) < 0) {
        fprintf(stderr, "pic: the key stays behind the passphrase: %s\n", err);
    } else {
        fprintf(stderr, "pic: the credential store's key is now in %s (pic auth rekey passphrase goes back).\n",
                pic_host_where(source));
    }
}

static int user_command(int argc, char **argv, const char *workspace) {
    char real[PATH_MAX];
    const char *ws = realpath(workspace, real) ? real : workspace;
    if (strcmp(argv[0], "login") == 0 && argc >= 2) {
        return login_command(argc - 1, argv + 1);
    }
    if (strcmp(argv[0], "logout") == 0 && argc == 2) {
        return logout_command(argv[1]);
    }
    if (strcmp(argv[0], "auth") == 0) {
        if (argc >= 2 && is_help_flag(argv[1])) {
            fputs("usage: pic auth [status] [--check | --refresh] [--active] [--expiring DAYS] [--json] [PROVIDER[:LABEL]]\n"
                  "       pic auth login PROVIDER [--api-key] [--as LABEL] [--command CMD] [--expires WHEN] [--no-browser] [--json]\n"
                  "       pic auth use PROVIDER LABEL [--for PATTERN] [--json] | PROVIDER --for PATTERN --clear [--json]\n"
                  "       pic auth logout PROVIDER[:LABEL] [--json]\n"
                  "       pic auth import VAR [PROVIDER] [--as LABEL] [--force]\n"
                  "       pic auth expires PROVIDER[:LABEL] DATE|Nd|never [--json]\n"
                  "       pic auth budget PROVIDER[:LABEL] AMOUNT|none [--period monthly|total] [--json]\n"
                  "       pic auth rekey keychain|file|passphrase | reset [--yes]\n",
                  stdout);
            return 0;
        }
        if (argc >= 2 && strcmp(argv[1], "login") == 0) {
            return auth_login(argc - 2, argv + 2);
        }
        if (argc >= 2 && strcmp(argv[1], "logout") == 0) {
            if (argc == 3 || (argc == 4 && strcmp(argv[3], "--json") == 0)) {
                auth_json = argc == 4;
                return logout_command(argv[2]);
            }
            return usage();
        }
        if (argc >= 2 && strcmp(argv[1], "reset") == 0) {
            return reset_command(argc - 2, argv + 2);
        }
        if (argc >= 2 && strcmp(argv[1], "use") == 0) {
            if (argc < 4) {
                return usage();
            }
            /* PROVIDER LABEL [--for PATTERN] [--json] | PROVIDER --for PATTERN --clear [--json] */
            const char *label = NULL, *pattern = NULL;
            int clear = 0, bad = 0;
            for (int k = 3; k < argc; k++) {
                if (strcmp(argv[k], "--json") == 0) {
                    auth_json = 1;
                } else if (strcmp(argv[k], "--clear") == 0) {
                    clear = 1;
                } else if (strcmp(argv[k], "--for") == 0 && k + 1 < argc) {
                    pattern = argv[++k];
                } else if (k == 3 && argv[k][0] != '-') {
                    label = argv[k];
                } else {
                    bad = 1;
                }
            }
            if (bad || (clear && (label || !pattern)) || (!clear && !label)) {
                fputs("usage: pic auth use PROVIDER LABEL [--for PATTERN] [--json] | PROVIDER --for PATTERN --clear [--json]\n",
                      stderr);
                return 2;
            }
            return pattern ? rule_command(argv[2], label, pattern) : use_command(argv[2], label);
        }
        if (argc >= 2 && strcmp(argv[1], "expires") == 0) {
            return argc >= 3 ? expires_command(argc - 2, argv + 2) : usage();
        }
        if (argc >= 2 && strcmp(argv[1], "budget") == 0) {
            return budget_command(argc - 2, argv + 2);
        }
        if (argc >= 2 && strcmp(argv[1], "import") == 0) {
            return argc >= 3 ? import_command(argc - 2, argv + 2) : usage();
        }
        if (argc >= 2 && strcmp(argv[1], "status") == 0) {
            if (json_events) {
                auth_json = 1;
            }
            return auth_status(argc - 2, argv + 2);
        }
        if (argc >= 2 && strcmp(argv[1], "rekey") == 0) {
            return argc == 3 ? rekey_command(argv[2]) : usage();
        }
        if (json_events) {
            auth_json = 1;
        }
        return auth_status(argc - 1, argv + 1);
    }
    if (strcmp(argv[0], "keys") == 0) {
        if (argc >= 2 && is_help_flag(argv[1])) {
            fputs("usage: pic keys [--json]\n"
                  "List stored credential names and dates (never secret values).\n",
                  stdout);
            return 0;
        }
        if ((argc == 1 && json_events) || (argc == 2 && strcmp(argv[1], "--json") == 0)) {
            main_keys_json_ctx k = {sqlite3_str_new(NULL), 0};
            char *out;
            sqlite3_str_appendall(k.t, "{\"keys\":[");
            if (pic_cred_each(print_key_json, &k) != 0) {
                sqlite3_free(sqlite3_str_finish(k.t));
                fputs("pic: cannot read ~/.pic/pic.sqlite\n", stderr);
                return 1;
            }
            sqlite3_str_appendall(k.t, "]}");
            out = sqlite3_str_finish(k.t);
            if (!out) {
                fputs("pic: out of memory\n", stderr);
                return 1;
            }
            puts(out);
            sqlite3_free(out);
            return 0;
        }
        if (argc == 1) {
            int n = 0;
            if (pic_cred_each(print_key, &n) != 0) {
                fputs("pic: cannot read ~/.pic/pic.sqlite\n", stderr);
                return 1;
            }
            if (n == 0) {
                puts("No stored keys (pic login PROVIDER stores one).");
            }
            return 0;
        }
    }
    if (strcmp(argv[0], "prompts") == 0 && argc >= 2 && is_help_flag(argv[1])) {
        fputs("usage: pic prompts [--json]\n"
              "List prompt templates from ~/.pic/prompts and trusted .pic/prompts.\n",
              stdout);
        return 0;
    }
    if (strcmp(argv[0], "prompts") == 0 && (argc == 1 || (argc == 2 && strcmp(argv[1], "--json") == 0))) {
        pic_prompts p;
        if (load_prompts(&p, workspace) != 0) {
            fputs("pic: out of memory\n", stderr);
            return 1;
        }
        pic_prompts_print(&p, stdout, argc == 2);
        pic_prompts_free(&p);
        return 0;
    }
    if (strcmp(argv[0], "skills") == 0 && argc >= 2 && is_help_flag(argv[1])) {
        fputs("usage: pic skills [--json]\n"
              "List skills from ~/.pic/skills and trusted .pic/skills.\n",
              stdout);
        return 0;
    }
    if (strcmp(argv[0], "skills") == 0 && (argc == 1 || (argc == 2 && strcmp(argv[1], "--json") == 0))) {
        pic_skills k;
        if (load_skills(&k, workspace, stderr) != 0) {
            fputs("pic: out of memory\n", stderr);
            return 1;
        }
        pic_skills_print(&k, stdout, argc == 2);
        pic_skills_free(&k);
        return 0;
    }
    if (strcmp(argv[0], "trust") == 0 && argc <= 2) {
        if (argc == 2) {
            if (strcmp(argv[1], "yes") != 0 && strcmp(argv[1], "no") != 0) {
                return usage();
            }
            if (pic_trust_set(ws, strcmp(argv[1], "yes") == 0) != 0) {
                fputs("pic: cannot write ~/.pic/pic.sqlite\n", stderr);
                return 1;
            }
        }
        {
            int t = pic_trust_get(ws);
            puts(t < 0 ? "undecided" : t ? "trusted" : "untrusted");
        }
        return 0;
    }
    if (strcmp(argv[0], "share") == 0 && argc <= 5) {
        char url[1024], err[512], *html = NULL, *dest;
        const char *to = NULL;
        int yes = 0, where = 0;
        size_t n = 0;
        for (int k = 1; k < argc; k++) {
            if (strcmp(argv[k], "--where") == 0) {
                where = 1;
            } else if (strcmp(argv[k], "--yes") == 0) {
                yes = 1;
            } else if (strcmp(argv[k], "--to") == 0 && k + 1 < argc) {
                to = argv[++k];
            } else {
                return usage();
            }
        }
        if (where) { /* where /share goes now */
            char *base = pic_share_address();
            if (pic_share_artifacts()) {
                printf("artifacts %s\n", base && *base ? base : "");
            } else {
                puts("gist");
            }
            free(base);
            return 0;
        }
        for (;;) { /* the page, on stdin */
            char *g = n + 65536 + 1 <= (size_t)256 << 20 ? realloc(html, n + 65536 + 1) : NULL;
            size_t got;
            if (!g) {
                free(html);
                fputs("pic: share: the page is too large or memory ran out\n", stderr);
                return 1;
            }
            html = g;
            got = fread(html + n, 1, 65536, stdin);
            n += got;
            if (got == 0) {
                break;
            }
        }
        html[n] = '\0';
        if (n == 0) {
            fputs("pic: share: no page on stdin\n", stderr);
            free(html);
            return 1;
        }
        dest = pic_share_check(to, err, sizeof err);
        if (!dest) {
            fprintf(stderr, "pic: share: %s\n", err);
            free(html);
            return 1;
        }
        if (!yes) { /* the person's yes: a prompt on the terminal, never on stdin (that is the page) */
            FILE *tty = isatty(STDERR_FILENO) ? fopen("/dev/tty", "r+") : NULL;
            char line[16] = "";
            if (tty) {
                (void)fprintf(tty, "Send this %zu KB page to %s? (y/N) ", (n + 1023) / 1024, dest);
                (void)fflush(tty);
                if (!fgets(line, sizeof line, tty)) {
                    line[0] = '\0';
                }
                (void)fclose(tty);
            }
            if (line[0] != 'y' && line[0] != 'Y') {
                fputs(tty ? "pic: share: not sent\n" : "pic: share: nothing is sent without a yes: answer the prompt on a terminal, or pass --yes\n", stderr);
                free(dest);
                free(html);
                return 1;
            }
        }
        if (pic_share_publish(to, html, n, url, sizeof url, err, sizeof err) != 0) {
            fprintf(stderr, "pic: share: %s\n", err);
            free(dest);
            free(html);
            return 1;
        }
        free(dest);
        free(html);
        puts(url);
        return 0;
    }
    if (strcmp(argv[0], "scoped-models") == 0) {
        if (argc == 1) {
            return pic_scoped_each(print_pattern, NULL) == 0 ? 0 : 1;
        }
        if (argc == 2 && strcmp(argv[1], "--clear") == 0) {
            return pic_scoped_set(NULL, 0) == 0 ? 0 : 1;
        }
        if (argc >= 3 && strcmp(argv[1], "--set") == 0) {
            return pic_scoped_set((const char *const *)(void *)(argv + 2), (size_t)argc - 2) == 0 ? 0 : 1;
        }
        return usage();
    }
    if (strcmp(argv[0], "bug") == 0 && argc == 2) {
        if (strcmp(argv[1], "--list") == 0) {
            return pic_bugs_each(print_bug, NULL) == 0 ? 0 : 1;
        }
        {
            long long id = pic_bug_add(ws, NULL, NULL, argv[1]);
            if (id < 0) {
                fputs("pic: cannot write ~/.pic/pic.sqlite\n", stderr);
                return 1;
            }
            printf("bug %lld recorded in ~/.pic/pic.sqlite (table picu_bug); nothing was sent\n", id);
        }
        return 0;
    }
    return usage();
}

static int print_result(pic_store *s, const char *id) {
    sqlite3_stmt *q = NULL;
    int rc = -1;
    if (sqlite3_prepare_v2(s->db, "SELECT is_error, result FROM pic_effect WHERE id=?", -1, &q, NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_int64(q, 1, strtoll(id, NULL, 10));
    if (sqlite3_step(q) == SQLITE_ROW) {
        printf("error=%d\n%s\n", sqlite3_column_int(q, 0),
               sqlite3_column_text(q, 1) ? (const char *)sqlite3_column_text(q, 1) : "");
        rc = 0;
    } else {
        (void)snprintf(s->err, sizeof s->err, "no tool call %s", id);
    }
    sqlite3_finalize(q);
    return rc;
}

/* The thinking level for model M, as Pi picks it: --thinking (an unsupported
 * level is an error naming the supported ones), else the model's saved level
 * (setting thinkingLevel:provider/id), else defaultThinkingLevel,
 * else medium; a saved level the model does not take is clamped. */
static int thinking_level(const pic_model *m, char *out, size_t cap, char *err, size_t errcap) {
    const char *levels[PIC_THINKING_LEVELS];
    char key[320], list[128], *saved = NULL;
    int n = pic_model_thinking_levels(m, levels);
    if (thinking_opt) {
        int ok = 0;
        for (int i = 0; i < n; i++) {
            ok |= strcmp(levels[i], thinking_opt) == 0;
        }
        if (!ok) {
            level_names(list, sizeof list, levels, n);
            (void)snprintf(err, errcap, "thinking level %s is not supported by %s/%s (supported: %s)", thinking_opt,
                           m->provider, m->id, list);
            return -1;
        }
        (void)snprintf(out, cap, "%s", thinking_opt);
        return 0;
    }
    if (snprintf(key, sizeof key, "thinkingLevel:%s/%s", m->provider, m->id) < (int)sizeof key) {
        saved = setting(key);
    }
    if (pic_thinking_index(saved) < 0) {
        free(saved);
        saved = setting("defaultThinkingLevel");
    }
    (void)snprintf(out, cap, "%s", pic_model_thinking_clamp(m, pic_thinking_index(saved) >= 0 ? saved : "medium"));
    free(saved);
    return 0;
}

/* What model_provider last made a provider for: the model ("provider/id"),
 * its thinking level, the endpoint and the workspace. */
static char built_model[200], built_thinking[16];
static const char *built_url, *built_workspace;

/* A provider for a model name ("provider/model") from the registry; url,
 * when not NULL, replaces the model's endpoint. */
static int model_provider(pic_provider *p, const char *name, const char *url, const char *workspace, char *err,
                          size_t errcap) {
    pic_model m;
    char level[16];
    if (pic_model_resolve(name, &m, err, errcap) != 0 || thinking_level(&m, level, sizeof level, err, errcap) != 0 ||
        pic_provider_for_model(p, &m, level, url, workspace, err, errcap) != 0) {
        return -1;
    }
    (void)snprintf(built_model, sizeof built_model, "%s/%s", m.provider, m.id);
    (void)snprintf(built_thinking, sizeof built_thinking, "%s", level);
    pic_cred_model(built_model); /* its provider's key follows the rules (keyFor:PATTERN) */
    built_url = url;
    built_workspace = workspace;
    return 0;
}

/* pic_store.provider_for: *P, made by model_provider, remade for a request
 * admitted with another model or thinking level (a request finishes with
 * its own, whoever runs it); the endpoint (--api-url) stays. */
static int provider_for(pic_store *s, pic_provider *p, const char *model, const char *thinking) {
    pic_provider next;
    const char *saved = thinking_opt, *prev_model = p->model[0] ? p->model : built_model;
    int rc;
    memset(&next, 0, sizeof next);
    { /* a model whose credential is unavailable here is not this run's to finish (nor to fail) */
        pic_model m;
        char why[PIC_ERR_CAP];
        if (pic_model_resolve(model, &m, s->err, sizeof s->err) != 0) {
            return -1;
        }
        pic_cred_model(model);
        if (pic_cred_ready(m.provider, m.key_env, m.key_literal, why, sizeof why) != 0) {
            if (!pic_model_available(m.provider)) {
                (void)snprintf(s->err, sizeof s->err, "its model %s needs a key: set %s or run `pic login %s`", model,
                               m.key_env[0] ? m.key_env : "the provider's key variable", m.provider);
            } else {
                (void)snprintf(s->err, sizeof s->err, "its model %s needs a key: %s", model, why);
            }
            pic_cred_model(prev_model);
            return -1;
        }
    }
    if (strcmp(p->model, built_model) == 0 && strcmp(model, built_model) == 0 &&
        strcmp(thinking ? thinking : "", built_thinking) == 0) {
        return 0;
    }
    thinking_opt = thinking && *thinking ? thinking : NULL;
    rc = model_provider(&next, model, built_url, built_workspace, s->err, sizeof s->err);
    thinking_opt = saved;
    if (rc != 0) {
        pic_cred_model(prev_model);
        if (next.free) {
            next.free(&next);
        }
        return -1;
    }
    if (context_window >= 0) {
        next.context_window = context_window;
    }
    p->free(p);
    *p = next;
    return 0;
}

static int acp_make_provider(pic_provider *p, const char *name, const char *thinking, const char *url,
                             const char *workspace, char *err, size_t errcap) {
    const char *saved = thinking_opt;
    int rc;
    if (thinking && *thinking) {
        thinking_opt = thinking;
    }
    rc = model_provider(p, name, url, workspace, err, errcap);
    thinking_opt = saved;
    return rc;
}

/* What TEXT expands to: a skill (/skill:name ARGS) or a prompt template
 * (/name ARGS), or NULL. For steering and follow-ups, where a skill that
 * has gone simply leaves the text as typed. */
static char *expand_command(void *workspace, const char *text);

/* What TEXT becomes: a skill, prompt template or MCP prompt expanded (expand_command), then the
 * MCP resources its @server:uri words name added; NULL when nothing changed. A resource that cannot
 * be read leaves the text as it was. */
static char *expand_template(void *workspace, const char *text) {
    char *expanded = strchr(text, '/') == text ? expand_command(workspace, text) : NULL, *with = NULL, err[PIC_ERR_CAP];
    if (strchr(expanded ? expanded : text, '@') &&
        pic_mcp_mentions(workspace, expanded ? expanded : text, &with, err, sizeof err) == 1) {
        free(expanded);
        return with;
    }
    return expanded;
}

static char *expand_command(void *workspace, const char *text) {
    pic_prompts templates;
    char *expanded = NULL;
    if (strncmp(text, "/skill:", 7) == 0) {
        if (pic_settings_bool("enableSkillCommands")) {
            pic_skills skills;
            char err[256];
            if (load_skills(&skills, workspace, NULL) == 0) {
                if (pic_skills_expand(&skills, text, &expanded, err, sizeof err) < 0) {
                    expanded = NULL;
                }
                pic_skills_free(&skills);
            }
        }
        return expanded;
    }
    if (strncmp(text, "/mcp__", 6) == 0) { /* an MCP server's prompt; one that fails is left as typed */
        char err[PIC_ERR_CAP];
        return pic_mcp_prompt_expand(workspace, text, &expanded, err, sizeof err) == 1 ? expanded : NULL;
    }
    if (text[0] == '/' && load_prompts(&templates, workspace) == 0) {
        expanded = pic_prompts_expand(&templates, text);
        pic_prompts_free(&templates);
    }
    return expanded;
}

/* pic_run, reading --commands from stdin meanwhile when asked to. */
/* pic send [--session ID] [--key K] [--expires SECS] [--wait] COMMAND-JSON
 * | prompt|steer|follow_up|abort [TEXT...]: one message into the conversation's
 * inbox, through the narrow open; delivered by the pic running it. */
static int send_message_command(const char *argv0, const char *db, const char *workspace, int argc, char **argv) {
    const char *session = "latest", *key = NULL, *type = NULL;
    long expires = 0;
    int wait = 0, k = 0, rc;
    char sid[64], got[64], state[16], text[8192] = "";
    char *line = NULL;
    pic_store s;
    pic_inbox_msg m;
    for (; k < argc && argv[k][0] == '-'; k++) {
        if (strcmp(argv[k], "--wait") == 0) {
            wait = 1;
        } else if (k + 1 >= argc) {
            return usage();
        } else if (strcmp(argv[k], "--session") == 0) {
            session = argv[++k];
        } else if (strcmp(argv[k], "--key") == 0) {
            key = argv[++k];
        } else if (strcmp(argv[k], "--expires") == 0) {
            char *end = NULL;
            expires = strtol(argv[++k], &end, 10);
            if (!end || *end || expires < 1 || expires > PIC_INBOX_MAX_SECONDS) {
                fputs("pic: --expires is 1 to 604800 seconds\n", stderr);
                return 2;
            }
        } else {
            return usage();
        }
    }
    if (k >= argc) {
        return usage();
    }
    if (argv[k][0] != '{') {
        type = argv[k];
        if (strcmp(type, "prompt") != 0 && strcmp(type, "steer") != 0 && strcmp(type, "follow_up") != 0 &&
            strcmp(type, "abort") != 0) {
            fprintf(stderr, "pic: send takes prompt, steer, follow_up or abort (or one RPC command as JSON), not %s\n", type);
            return 2;
        }
        for (int j = k + 1; j < argc; j++) {
            size_t n = strlen(text);
            if (n + strlen(argv[j]) + 2 > sizeof text) {
                fputs("pic: the message is too long for the command line; send it as JSON\n", stderr);
                return 2;
            }
            (void)snprintf(text + n, sizeof text - n, "%s%s", n ? " " : "", argv[j]);
        }
        if ((strcmp(type, "abort") == 0) != !text[0]) {
            fputs(strcmp(type, "abort") == 0 ? "pic: abort takes no text\n" : "pic: a prompt, steer or follow-up needs its text\n", stderr);
            return 2;
        }
    } else if (k + 1 != argc) {
        return usage();
    }
    if (pic_open_narrow(&s, db) != 0 || pic_session_resolve(&s, session, sid, sizeof sid) != 0) {
        fprintf(stderr, "pic: %s\n", s.err);
        pic_close(&s);
        return 1;
    }
    if (type) {
        sqlite3_stmt *q = NULL;
        if (sqlite3_prepare_v2(s.db, "SELECT json_patch('{}', json_object('type', ?1, 'message', nullif(?2, '')))", -1, &q, NULL) ==
            SQLITE_OK) {
            sqlite3_bind_text(q, 1, type, -1, SQLITE_STATIC);
            sqlite3_bind_text(q, 2, text, -1, SQLITE_STATIC);
            if (sqlite3_step(q) == SQLITE_ROW) {
                line = strdup((const char *)sqlite3_column_text(q, 0));
            }
        }
        sqlite3_finalize(q);
    }
    memset(&m, 0, sizeof m);
    m.session = sid;
    m.key = key;
    m.line = type ? line : argv[k];
    m.sender = "cli";
    m.expires_s = expires;
    rc = m.line ? pic_inbox_accept(&s, &m, got, sizeof got, state, sizeof state) : -1;
    free(line);
    if (rc != 0) {
        fprintf(stderr, "pic: %s\n", m.line ? s.err : "out of memory");
        pic_close(&s);
        return 1;
    }
    {
        char *standing = NULL, self[PATH_MAX], ws[PATH_MAX];
        int bad = 0, prompt = type && strcmp(type, "prompt") == 0;
        if (!type) { /* a whole RPC command: its type */
            sqlite3_stmt *t = NULL;
            if (sqlite3_prepare_v2(s.db, "SELECT json_extract(?1, '$.type') = 'prompt'", -1, &t, NULL) == SQLITE_OK) {
                sqlite3_bind_text(t, 1, argv[k], -1, SQLITE_STATIC);
                prompt = sqlite3_step(t) == SQLITE_ROW && sqlite3_column_int(t, 0) == 1;
            }
            sqlite3_finalize(t);
        }
        if (strcmp(state, "pending") == 0) { /* nothing running there: a prompt wakes it, as send_message's does */
            self_path(argv0, self, sizeof self);
            pic_peer_self(self);
            standing = pic_peer_standing(&s, db, realpath(workspace, ws) ? ws : workspace, sid, got, prompt, &bad);
        }
        if (!wait) {
            printf("%s %s\n", state, got);
        }
        if (standing) { /* stderr: scripts read the state and key on stdout */
            fprintf(stderr, "%s\n", standing);
        }
        free(standing);
        if (!wait) {
            pic_close(&s);
            return 0;
        }
    }
    for (;;) { /* --wait: until it is delivered, refused or expired; its response line */
        char *response = NULL;
        struct timespec ts = {0, 100000000L};
        rc = pic_inbox_status(&s, got, state, sizeof state, &response);
        if (rc == 0 && strcmp(state, "pending") == 0 && pic_inbox_expire(&s, got) == 0) {
            free(response); /* settled now if its time has passed */
            rc = pic_inbox_status(&s, got, state, sizeof state, &response);
        }
        if (rc != 0 || strcmp(state, "pending") != 0) {
            if (rc == 0) {
                puts(response ? response : state);
            }
            free(response);
            break;
        }
        (void)nanosleep(&ts, NULL);
    }
    pic_close(&s);
    return rc == 0 && strcmp(state, "delivered") == 0 ? 0 : 1;
}

/* The wakes of SESSION (NULL: the journal's), not ended unless ALL, one line each (JSON: the
 * array), under HEADING (NULL: none) when there are any. 0, or 1 with the error said. */
static int print_wakes(pic_store *s, const char *session, int all, int json, const char *heading) {
    sqlite3_stmt *q = NULL;
    long long now = pic_wake_now_ms();
    int shown = 0;
    char *list = pic_wake_list(s, session, all);
    if (!list) {
        fprintf(stderr, "pic: %s\n", s->err);
        return 1;
    }
    if (json) {
        printf("%s\n", list);
        free(list);
        return 0;
    }
    if (sqlite3_prepare_v2(s->db,
                           "SELECT json_extract(value, '$.name'), json_extract(value, '$.state'), json_extract(value, '$.everyMs'),"
                           " json_extract(value, '$.dueMs'), json_extract(value, '$.fires'), json_extract(value, '$.cost'),"
                           " json_extract(value, '$.session'), coalesce(json_extract(value, '$.why'), ''),"
                           " pic_line(coalesce(nullif(json_extract(value, '$.prompt'), ''), json_extract(value, '$.command')), 50),"
                           " json_extract(value, '$.late'), json_extract(value, '$.kind') = 'monitor',"
                           " json_extract(value, '$.kind') = 'goal', json_extract(value, '$.rounds'), json_extract(value, '$.maxRounds')"
                           " FROM json_each(?1)",
                           -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, list, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW) {
            char every[24], when[48];
            const char *state = (const char *)sqlite3_column_text(q, 1), *why = (const char *)sqlite3_column_text(q, 7);
            long long due = sqlite3_column_int64(q, 3);
            if (!shown++ && heading) {
                printf("%s\n", heading);
            }
            pic_wake_every_text(sqlite3_column_int64(q, 2), every, sizeof every);
            if (sqlite3_column_int(q, 10)) {
                (void)snprintf(every, sizeof every, "line");
            } else if (sqlite3_column_int(q, 11)) {
                (void)snprintf(every, sizeof every, "round");
            }
            if (strcmp(state, "active") != 0) {
                (void)snprintf(when, sizeof when, "%s", state);
            } else if (sqlite3_column_int(q, 10)) {
                (void)snprintf(when, sizeof when, "watching");
            } else if (sqlite3_column_int(q, 11)) {
                (void)snprintf(when, sizeof when, "round %lld of %lld", (long long)sqlite3_column_int64(q, 12),
                               (long long)sqlite3_column_int64(q, 13));
            } else if (sqlite3_column_int(q, 9)) {
                (void)snprintf(when, sizeof when, "not firing");
            } else if (due <= now) {
                (void)snprintf(when, sizeof when, "due now");
            } else {
                (void)snprintf(when, sizeof when, "next in %llds", (due - now + 999) / 1000);
            }
            printf("%-5s every %-5s %-14s %4lld runs  $%.2f  %s  %s%s%s%s\n", (const char *)sqlite3_column_text(q, 0), every, when,
                   (long long)sqlite3_column_int64(q, 4), sqlite3_column_double(q, 5), (const char *)sqlite3_column_text(q, 6),
                   (const char *)sqlite3_column_text(q, 8), *why ? "  (" : "", why, *why ? ")" : "");
        }
    }
    sqlite3_finalize(q);
    free(list);
    return 0;
}

/* pic answer: the questions conversations wait on a person for (ask.h). Alone, the open ones of
 * every conversation ([--json]); ID VALUE answers one, VALUE read as JSON (true, false, null,
 * "text") when it is JSON and as text otherwise. The narrow open: no lease. */
static int answer_command(const char *db, int argc, char **argv) {
    pic_store s;
    int json = argc >= 1 && strcmp(argv[0], "--json") == 0, rc = 1;
    if ((argc != 2 || argv[0][0] == '-') && !(argc == 0 || (argc == 1 && json))) {
        return usage();
    }
    if (pic_open_narrow(&s, db) != 0) {
        fprintf(stderr, "pic: %s\n", s.err);
        pic_close(&s);
        return 1;
    }
    if (argc < 2) {
        char *list = pic_ask_list(&s, NULL, -1, 100);
        sqlite3_stmt *q = NULL;
        if (!list) {
            fprintf(stderr, "pic: %s\n", s.err);
        } else if (json) {
            printf("%s\n", list);
            rc = 0;
        } else if (sqlite3_prepare_v2(s.db,
                                      "SELECT json_extract(value, '$.id'), json_extract(value, '$.session'), json_extract(value, '$.kind'),"
                                      " json_extract(value, '$.title'), coalesce((SELECT group_concat(json_extract(o.value, '$.label'), ' | ') FROM"
                                      " json_each(value, '$.options') o), '') FROM json_each(?1)",
                                      -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, list, -1, SQLITE_STATIC);
            while (sqlite3_step(q) == SQLITE_ROW) {
                const char *opts = (const char *)sqlite3_column_text(q, 4);
                printf("%s  %s  %s  %s%s%s\n", (const char *)sqlite3_column_text(q, 0), (const char *)sqlite3_column_text(q, 1),
                       (const char *)sqlite3_column_text(q, 2), (const char *)sqlite3_column_text(q, 3), *opts ? "  " : "", opts);
            }
            rc = 0;
        }
        sqlite3_finalize(q);
        free(list);
    } else {
        char *standing = NULL, *value = NULL;
        const char *id = argv[0];
        sqlite3_stmt *q = NULL;
        if (sqlite3_prepare_v2(s.db, "SELECT iif(json_valid(?1), json(?1), json_quote(?1))", -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, argv[1], -1, SQLITE_STATIC);
            if (sqlite3_step(q) == SQLITE_ROW) {
                value = strdup((const char *)sqlite3_column_text(q, 0));
            }
        }
        sqlite3_finalize(q);
        rc = value ? pic_ask_answer(&s, id, value, "terminal", &standing) : -1;
        if (rc == PIC_ASK_ANSWERED) {
            printf("answered %s\n", id);
        } else if (rc == PIC_ASK_ALREADY) {
            fprintf(stderr, "pic: question %s was answered already: %s\n", id, standing ? standing : "");
        } else if (rc == PIC_ASK_EXPIRED) {
            fprintf(stderr, "pic: question %s expired unanswered\n", id);
        } else {
            fprintf(stderr, "pic: %s\n", s.err[0] ? s.err : "out of memory");
        }
        rc = rc == PIC_ASK_ANSWERED ? 0 : 1;
        free(standing);
        free(value);
    }
    pic_close(&s);
    return rc;
}

/* pic loop: loops (wake.h). [--session ID] [EVERY] PROMPT starts one (in a new conversation without
 * --session); alone, the list ([--all] the ended too, [--json]); pause, resume or stop ID; fire: what
 * is due now, as the terminal and pic remote do on their own. The narrow open: no lease. */
static int loop_command(const char *db, const char *workspace, const char *model, const char *kind, int argc, char **argv) {
    const char *session = NULL;
    int json = 0, all = 0, k = 0, rc = 1, done = 0, restart = 0;
    int monitor = strcmp(kind, "monitor") == 0, goal = strcmp(kind, "goal") == 0;
    const char *check = NULL;
    long rounds = 0;
    pic_store s;
    for (; k < argc && argv[k][0] == '-' && argv[k][1] == '-'; k++) {
        if (strcmp(argv[k], "--json") == 0) {
            json = 1;
        } else if (strcmp(argv[k], "--all") == 0) {
            all = 1;
        } else if (strcmp(argv[k], "--session") == 0 && k + 1 < argc) {
            session = argv[++k];
        } else if (monitor && strcmp(argv[k], "--done") == 0) {
            done = 1;
        } else if (monitor && strcmp(argv[k], "--restart") == 0) {
            restart = 1;
        } else if (goal && strcmp(argv[k], "--check") == 0 && k + 1 < argc) {
            check = argv[++k];
        } else if (goal && strcmp(argv[k], "--rounds") == 0 && k + 1 < argc) {
            rounds = strtol(argv[++k], NULL, 10);
            if (rounds < 1) {
                fputs("pic: --rounds is at least 1\n", stderr);
                return 2;
            }
        } else {
            return usage();
        }
    }
    /* a loop in a workspace pic has not run in yet makes its journal */
    if (access(db, F_OK) == 0 || k == argc ? pic_open_narrow(&s, db) != 0 : pic_open(&s, db) != 0) {
        fprintf(stderr, "pic: %s\n", s.err);
        pic_close(&s);
        return 1;
    }
    if (k == argc) { /* the list */
        char sid[64];
        if (session && pic_session_resolve(&s, session, sid, sizeof sid) != 0) {
            fprintf(stderr, "pic: %s\n", s.err);
        } else {
            rc = print_wakes(&s, session ? sid : NULL, all, json, NULL);
        }
    } else if (argc - k == 1 && strcmp(argv[k], "fire") == 0) {
        int fired = 0;
        long long next = 0;
        if (pic_wake_due(&s, workspace, NULL, 1, &fired, &next) != 0) {
            fprintf(stderr, "pic: %s\n", s.err);
        } else {
            printf("%d fired\n", fired);
            rc = 0;
        }
    } else if (argc - k == 2 && (strcmp(argv[k], "pause") == 0 || strcmp(argv[k], "resume") == 0 || strcmp(argv[k], "stop") == 0 ||
                                 strcmp(argv[k], "approve") == 0 || strcmp(argv[k], "decline") == 0)) {
        long long id = 0;
        int decide = strcmp(argv[k], "approve") == 0 || strcmp(argv[k], "decline") == 0;
        if (pic_wake_resolve(&s, argv[k + 1], &id) != 0 || /* % 2: decided so already (2) is done too */
            (decide ? pic_wake_answer(&s, id, argv[k][0] == 'a', "terminal") % 2 : pic_wake_set(&s, id, argv[k], NULL)) != 0) {
            fprintf(stderr, "pic: %s: %s\n", argv[k + 1], s.err);
        } else {
            printf("%s %s\n", strcmp(argv[k], "pause") == 0 ? "paused" : strcmp(argv[k], "resume") == 0 ? "resumed"
                               : strcmp(argv[k], "approve") == 0 ? "approved" : strcmp(argv[k], "decline") == 0 ? "declined" : "stopped",
                   argv[k + 1]);
            rc = 0;
        }
    } else { /* a new loop, [EVERY] PROMPT, or monitor, COMMAND */
        pic_wake_new w;
        long long id = 0, every = 0;
        char text[8192] = "", sid[64] = "", ev[24];
        if (!monitor && !goal && argc - k >= 2 && pic_wake_parse_every(argv[k], &every) == 0) {
            k++;
        }
        for (int j = k; j < argc; j++) {
            size_t n = strlen(text);
            if (n + strlen(argv[j]) + 2 > sizeof text) {
                fputs("pic: the prompt is too long for the command line\n", stderr);
                pic_close(&s);
                return 2;
            }
            (void)snprintf(text + n, sizeof text - n, "%s%s", n ? " " : "", argv[j]);
        }
        memset(&w, 0, sizeof w);
        w.session = session;
        w.kind = kind;
        w.prompt = monitor ? "" : text;
        w.command = monitor ? text : NULL;
        w.workspace = workspace;
        w.done = done;
        w.restart = restart;
        w.check = check;
        w.rounds = rounds;
        w.every_ms = every;
        w.creator = "cli";
        w.model = model;
        if ((rc = pic_wake_create(&s, &w, &id, sid, sizeof sid)) != 0) {
            fprintf(stderr, "pic: %s\n", s.err);
            rc = 1;
        } else if (goal) {
            printf("goal G%lld in conversation %s: round 1 now; %s; stops at %ld rounds or 3 rounds with no progress\n", id, sid,
                   check ? "met when its check exits 0" : "met when the model says so", rounds ? rounds : (long)PIC_WAKE_GOAL_ROUNDS);
        } else if (monitor) {
            printf("monitor M%lld in conversation %s: %s, while pic is open here or pic remote runs; ends in 7 days\n", id, sid,
                   done ? "wakes it once, when the command exits" : "each new line of the command's output wakes it");
        } else {
            pic_wake_every_text(every ? every : PIC_WAKE_SELF_PACED_MS, ev, sizeof ev);
            printf("loop L%lld every %s in conversation %s: first run now, while pic is open here or pic remote runs; ends in 7 days\n",
                   id, ev, sid);
        }
    }
    pic_close(&s);
    return rc;
}

/* pic attach [--session ID | -c] [--from SEQ] [--format json|text] [-i]
 * [--no-follow]. With -i, a line typed while nothing runs starts a request
 * as pic ask --session would, with the --model and --thinking given here. */
static int attach_command(const char *argv0, const char *db, const char *workspace, const char *thinking,
                          const char *key_model, int argc, char **argv) {
    char self[PATH_MAX];
    pic_attach_options o = {db, "latest", -1, 0, 0, 1, self, workspace, model_flag, thinking, key_model};
    self_path(argv0, self, sizeof self);
    for (int k = 0; k < argc; k++) {
        if (strcmp(argv[k], "-c") == 0 || strcmp(argv[k], "--continue") == 0) {
            o.session = "latest";
        } else if (strcmp(argv[k], "-i") == 0) {
            o.interactive = 1;
        } else if (strcmp(argv[k], "--no-follow") == 0) {
            o.follow = 0;
        } else if (k + 1 >= argc) {
            return usage();
        } else if (strcmp(argv[k], "--session") == 0) {
            o.session = argv[++k];
        } else if (strcmp(argv[k], "--from") == 0) {
            char *end = NULL;
            o.from = strcmp(argv[k + 1], "end") == 0 ? (end = argv[k + 1] + 3, -2) : strtoll(argv[k + 1], &end, 10);
            k++;
            if (!end || *end || o.from < -2 || o.from == -1) {
                fputs("pic: --from takes an entry number (0: the whole conversation) or end\n", stderr);
                return 2;
            }
        } else if (strcmp(argv[k], "--format") == 0) {
            k++;
            if (strcmp(argv[k], "text") != 0 && strcmp(argv[k], "json") != 0) {
                fputs("pic: --format is json or text\n", stderr);
                return 2;
            }
            o.text = strcmp(argv[k], "text") == 0;
        } else {
            return usage();
        }
    }
    return pic_attach_main(&o);
}

static void remote_show_qr(const char *text);

/* pic remote-control | rc [--session ID] [--ssh | --link]: what /remote-control shows, on stdout:
 * the phone page's address for the conversation and its QR code, or how to pair a phone; --link
 * the address alone; --ssh the ssh command and its checks. The conversation: --session's, else
 * the latest when there is a journal (none: the command continues the latest, -c). */
static int remote_command(const char *argv0, const char *db, const char *workspace, int argc, char **argv) {
    char self[PATH_MAX], real[PATH_MAX], sid[64] = "", link[2048];
    const char *session = NULL, *ws;
    int ssh = 0, only_link = 0, phones;
    for (int k = 0; k < argc; k++) {
        if (strcmp(argv[k], "--session") == 0 && k + 1 < argc) {
            session = argv[++k];
        } else if (strcmp(argv[k], "--ssh") == 0) {
            ssh = 1;
        } else if (strcmp(argv[k], "--link") == 0) {
            only_link = 1;
        } else {
            return usage();
        }
    }
    if (ssh && only_link) {
        return usage();
    }
    if (!session || *session) { /* --session "": no conversation yet (the terminal's new one) */
        pic_store s;
        struct stat st;
        if (stat(db, &st) == 0 && pic_open_narrow(&s, db) == 0) {
            if (pic_session_resolve(&s, session ? session : "latest", sid, sizeof sid) != 0) {
                sid[0] = '\0';
                if (session) {
                    fprintf(stderr, "pic: %s\n", s.err);
                    pic_close(&s);
                    return 1;
                }
            }
            pic_close(&s);
        } else if (session) {
            (void)snprintf(sid, sizeof sid, "%s", session);
        }
    }
    ws = realpath(workspace, real) ? real : workspace;
    if (ssh) {
        tui_remote r;
        char *page;
        self_path(argv0, self, sizeof self);
        tui_remote_info(&r, self, ws, sid);
        if (!(page = tui_remote_page(&r))) {
            fputs("pic: out of memory\n", stderr);
            return 1;
        }
        fputs(page, stdout);
        free(page);
        return 0;
    }
    phones = pic_remote_link(sid, link, sizeof link);
    if (phones < 0) {
        fputs("pic: the phone's address is too long\n", stderr);
        return 1;
    }
    if (only_link) {
        if (phones == 0) {
            fputs("pic: no phone is paired: pic remote pair\n", stderr);
            return 1;
        }
        puts(link);
        return 0;
    }
    if (phones == 0) {
        puts("No phone is paired yet. Pair one with pic remote pair (or /rc in pic), then run pic rc again.");
        puts("ssh instead: pic rc --ssh");
        return 0;
    }
    puts(sid[0] ? "Open this conversation on your phone: scan the code with its camera, or open the address."
                : "Open pic on your phone: scan the code with its camera, or open the address.");
    remote_show_qr(link);
    puts(link);
    puts(pic_remote_running() ? "pic remote is running." : "pic remote is not running: start it with pic remote (or /rc in pic).");
    return 0;
}

/* pic remote pair's QR code: white on black on a terminal, else dark modules on the page. */
static void remote_show_qr(const char *text) {
    int rows = 0, tty = isatty(STDOUT_FILENO);
    char *qr = tui_remote_qr(text, tty, &rows);
    if (!qr) {
        return;
    }
    if (!tty) {
        fputs(qr, stdout);
    } else {
        for (char *at = qr, *nl; (nl = strchr(at, '\n')) != NULL; at = nl + 1) {
            *nl = '\0';
            printf("\x1b[38;5;231;48;5;16m%s\x1b[0m\n", at);
        }
    }
    free(qr);
}

/* The command table is up in every run, so the inbox (pic send, pic
 * attach) can deliver through it; --mode rpc has started its own. */
static int run_with_commands(pic_store *s, const char *workspace, pic_provider *provider, int exec_seconds) {
    int rc, own = !pic_commands_active();
    if (own) {
        pic_commands_start(s, main_commands ? STDIN_FILENO : -1, expand_template, (void *)(uintptr_t)workspace);
    }
    rc = pic_run(s, workspace, provider, exec_seconds);
    if (own) {
        pic_commands_stop();
    }
    return rc;
}

typedef struct {
    const char *skip;
    char list[200];
} other_keys;

static int other_key_entry(void *ctx, const pic_cred_entry *e) {
    other_keys *o = ctx;
    size_t used = strlen(o->list);
    if (strcmp(e->label, o->skip) != 0 && strcmp(e->kind, "env") != 0 && strcmp(e->kind, "file") != 0 &&
        used + strlen(e->label) + 3 < sizeof o->list) {
        (void)snprintf(o->list + used, sizeof o->list - used, "%s%s", used ? ", " : "", e->label);
    }
    return 0;
}

/* A request refused for its key has said so already, on stderr, as it failed: the final line then
 * names the provider's other stored keys instead of saying it again. */
static void key_failure_hint(pic_store *s) {
    pic_model m;
    char probe[128], err[256];
    other_keys o = {s->credential_label, ""};
    if (strncmp(s->err, "submission ", 11) != 0 || !(s->key_state == PIC_KEY_INVALID || s->key_state == PIC_KEY_CREDIT ||
                                                      s->key_state == PIC_KEY_LIMITED) || !s->credential_provider[0]) {
        return;
    }
    (void)snprintf(probe, sizeof probe, "%s/x", s->credential_provider);
    if (pic_model_resolve(probe, &m, err, sizeof err) == 0) {
        if (m.saved_endpoint) {
            if (m.endpoint_custom_api) {
                (void)snprintf(s->err, sizeof s->err,
                               "the request failed (above); update credentials with: pic endpoints add %s %s --api %s %s",
                               m.provider, m.base_url, m.api, m.auth_basic ? "--basic" : "--key");
            } else {
                (void)snprintf(s->err, sizeof s->err,
                               "the request failed (above); update credentials with: pic endpoints add %s %s %s",
                               m.provider, m.base_url, m.auth_basic ? "--basic" : "--key");
            }
            return;
        }
        (void)pic_cred_entries(s->credential_provider, m.key_env, m.key_literal, other_key_entry, &o);
    }
    if (o.list[0]) {
        (void)snprintf(s->err, sizeof s->err, "%s also has the stored keys %s: pic --key LABEL uses one for a run, pic auth use %s LABEL "
                       "from now on", s->credential_provider, o.list, s->credential_provider);
    } else {
        (void)snprintf(s->err, sizeof s->err, "the request failed (above); %s has no other stored key (pic auth login %s --as LABEL adds one)",
                       s->credential_provider, s->credential_provider);
    }
}

/* submit under a fresh key, run with the model's provider, print the answer. */
/* SessionStart and UserPromptSubmit for a prompt to SESSION (NULL: a new
 * conversation, whose id is chosen now, so hooks see it, and *fresh set).
 * The conversation's id goes to sid; the prompt's first UserPromptSubmit
 * run to *first, for its admission to claim. A conversation still busy
 * with a request is refused before any hook runs. 0 to go on; -1 when the
 * prompt is rejected or on an error (s->err). */
static int hook_conversation(pic_store *s, const char *session, char sid[64], int *fresh, const char *text, int64_t *first) {
    *fresh = !session;
    *first = 0;
    if (session) {
        sqlite3_stmt *q = NULL;
        int busy = 0;
        /* One another pic is working is refused before any hook runs, naming it. */
        if (pic_session_resolve(s, session, sid, 64) != 0 || pic_lease(s, sid, PIC_LEASE_WAIT_MS) != 0) {
            sid[0] = '\0';
            return -1;
        }
        if (sqlite3_prepare_v2(s->db, "SELECT count(*) FROM pic_submission WHERE session_id = ? AND status = 'admitted'", -1, &q,
                               NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, sid, -1, SQLITE_STATIC);
            busy = sqlite3_step(q) == SQLITE_ROW && sqlite3_column_int(q, 0) > 0;
        }
        sqlite3_finalize(q);
        if (busy) {
            (void)snprintf(s->err, sizeof s->err, "session %s is still working on a request (pic run finishes it)", sid);
            sid[0] = '\0';
            return -1;
        }
    } else if (ask_new_id) {
        (void)snprintf(sid, 64, "%s", ask_new_id);
    } else {
        for (;;) { /* a fresh id, as the journal makes them */
            unsigned char r[4];
            sqlite3_stmt *q = NULL;
            int taken = 1;
            if (pic_platform_get()->entropy(r, sizeof r) != 0) {
                (void)snprintf(s->err, sizeof s->err, "no randomness for a conversation id");
                return -1;
            }
            (void)snprintf(sid, 64, "%02x%02x%02x%02x", r[0], r[1], r[2], r[3]);
            if (sqlite3_prepare_v2(s->db, "SELECT count(*) FROM pic_session WHERE id = ?", -1, &q, NULL) == SQLITE_OK) {
                sqlite3_bind_text(q, 1, sid, -1, SQLITE_STATIC);
                taken = sqlite3_step(q) != SQLITE_ROW || sqlite3_column_int(q, 0) != 0;
            }
            sqlite3_finalize(q);
            if (!taken) {
                break;
            }
        }
    }
    if (pic_hooks_session_start(s, sid, session ? "resume" : "startup") != 0) {
        return -1;
    }
    return pic_hooks_prompt(s, sid, text, NULL, first) == 0 ? 0 : -1;
}

/* A standalone process (not the line mode, not a terminal's child) ends the
 * conversation it started on its way out. */
static void end_own(pic_store *s, const char *sid) {
    if (s->hooks && sid[0] && !quiet && !pic_hooks_owned(s->hooks)) {
        char saved[PIC_ERR_CAP];
        int interrupted = pic_interrupted;
        (void)snprintf(saved, sizeof saved, "%s", s->err);
        /* Clear the flag and drain the interrupt pipe so the signal that stopped
         * the request does not stop or busy-spin the hook that tells of it. */
        pic_interrupt_reset();
        if (pic_hooks_session_end(s, sid, "other") != 0) {
            fprintf(stderr, "pic: warning: SessionEnd hooks: %s\n", s->err);
        }
        if (interrupted) {
            pic_interrupted = interrupted;
            pic_interrupt_notify();
        }
        (void)snprintf(s->err, sizeof s->err, "%s", saved);
    }
}

static int ask(pic_store *s, const char *workspace, const char *model, const char *url, int exec_seconds,
               const char *session, const char *text, pic_image *images, size_t nimages) {
    char key[64], joined[64] = "", sid[64] = "";
    int fresh = 0;
    int64_t first = 0;
    pic_provider provider;
    char *expanded = NULL;
    int duplicate = 0, rc;
    int64_t now = pic_platform_get()->wall_ns();
    (void)snprintf(key, sizeof key, "ask-%lld-%09ld-%ld", (long long)(now / 1000000000), (long)(now % 1000000000),
                   (long)getpid());
    memset(&provider, 0, sizeof provider);
    /* If the target conversation is already held by another pic process, refuse before credential preflight. */
    if (session && *session) {
        char held_sid[64];
        if (pic_session_resolve(s, session, held_sid, sizeof held_sid) == 0) {
            long holder = pic_lease_holder(s, held_sid);
            if (holder != 0) {
                (void)snprintf(s->err, sizeof s->err, "conversation %s is in use by another pic process (pid %ld)",
                               held_sid, holder);
                return -1;
            }
        }
    }
    /* The provider first: a model that cannot be had leaves nothing admitted. */
    if (model_provider(&provider, model, url, workspace, s->err, sizeof s->err) != 0) {
        if (provider.free) {
            provider.free(&provider);
        }
        return -1;
    }
    { /* a sealed key is opened now: a request that cannot have it journals nothing */
        pic_model m;
        if (pic_model_resolve(built_model, &m, s->err, sizeof s->err) != 0 ||
            pic_cred_ready(m.provider, m.key_env, m.key_literal, s->err, sizeof s->err) != 0) {
            provider.free(&provider);
            return -1;
        }
    }
    if (strncmp(text, "/skill:", 7) == 0) { /* a skill: submit its instructions and the arguments */
        if (pic_settings_bool("enableSkillCommands")) {
            pic_skills skills;
            int found = 0;
            if (load_skills(&skills, workspace, NULL) == 0) {
                found = pic_skills_expand(&skills, text, &expanded, s->err, sizeof s->err);
                pic_skills_free(&skills);
            }
            if (found < 0) {
                provider.free(&provider);
                return -1;
            }
        }
    } else if (strncmp(text, "/mcp__", 6) == 0) { /* an MCP server's prompt: one that cannot be had is an error */
        if (pic_mcp_prompt_expand(workspace, text, &expanded, s->err, sizeof s->err) < 0) {
            provider.free(&provider);
            return -1;
        }
    } else {
        expanded = expand_command((void *)(uintptr_t)workspace, text); /* a prompt template */
    }
    { /* @server:uri: the MCP resources it names, read now; one that cannot be had is an error */
        char *with = NULL;
        int m = strchr(expanded ? expanded : text, '@') ? pic_mcp_mentions(workspace, expanded ? expanded : text, &with,
                                                                             s->err, sizeof s->err)
                                                         : 0;
        if (m < 0) {
            free(expanded);
            provider.free(&provider);
            return -1;
        }
        if (m == 1) {
            free(expanded);
            expanded = with;
        }
    }
    /* Hooks see the conversation before the prompt is admitted, so a new one
     * gets its id now; UserPromptSubmit may reject the prompt. */
    if (s->hooks) {
        catch_interrupt_and_term();
    }
    if (s->hooks && hook_conversation(s, session, sid, &fresh, text, &first) != 0) {
        free(expanded);
        end_own(s, sid);
        provider.free(&provider);
        return -1;
    }
    { /* convert/resize (or block) images and attach any hints after the text, as Pi does */
        pic_image_prep prep = {pic_settings_bool("images.autoResize"), pic_settings_bool("images.blockImages"), NULL, 0};
        char *with_notes = pic_image_prepare_ex(expanded ? expanded : text, images, &nimages, &prep, s->err, sizeof s->err);
        s->model = built_model; /* the request keeps its model and level, to finish with them */
        s->thinking = built_thinking;
        rc = with_notes ? pic_submit_hooked(s, key, with_notes, images, nimages, fresh ? NULL : sid[0] ? sid : session,
                                            fresh ? sid : !session ? ask_new_id : NULL, first, &duplicate, joined,
                                            sizeof joined)
                        : -1;
        s->model = s->thinking = NULL;
        pic_image_prep_free(&prep);
        free(with_notes);
    }
    free(expanded);
    if (rc != 0) {
        end_own(s, sid);
        provider.free(&provider);
        return -1;
    }
    if (name_opt && joined[0]) {
        if (pic_session_name(s, joined, name_opt) != 0) {
            end_own(s, sid);
            provider.free(&provider);
            return -1;
        }
        name_opt = NULL;
    }
    { /* this request runs first, and commands steer it, whatever else the journal holds */
        sqlite3_stmt *q = NULL;
        if (sqlite3_prepare_v2(s->db, "SELECT id FROM pic_submission WHERE request_key = ?", -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, key, -1, SQLITE_STATIC);
            if (sqlite3_step(q) == SQLITE_ROW) {
                s->running = sqlite3_column_int64(q, 0);
            }
        }
        sqlite3_finalize(q);
    }
    if (ask_admitted) {
        ask_admitted(ask_admitted_ctx);
    }
    if (!quiet) {
        fprintf(stderr, "pic: session %s, request %s (pic cancel %s to stop it)\n", joined, key, key);
    }
    if (session != joined && joined[0] && quiet) {
        (void)snprintf(last_session, sizeof last_session, "%s", joined);
    }
    s->provider_for = provider_for;
    s->session_only = 1; /* its own conversation's requests: another's unfinished one is left to it */
    pic_events *prev_ev = pic_events_get_active();
    pic_events_init(&events, stdout, stderr, json_events, !json_events && (force_stream || isatty(STDOUT_FILENO)));
    s->events = &events;
    if (json_events) {
        pic_events_set_active(&events);
    }
    if (context_window >= 0) {
        provider.context_window = context_window;
    }
    skills_budget_warning(workspace, provider.context_window);
    catch_interrupt();
    rc = run_with_commands(s, workspace, &provider, exec_seconds);
    if (json_events) {
        if (pic_push_ready && pic_push_fd >= 0) {
            pic_push_ready();
        }
        pic_events_set_active(prev_ev);
    }
    provider.free(&provider);
    if (rc != 0 && !json_events) {
        key_failure_hint(s);
    }
    /* A pic ask on its own ends the conversation it started; the line mode
     * and the terminal (which owns its children's) end theirs on exit. */
    end_own(s, sid);
    /* The conversation as a Pi session file, for ctx (PIC_PI_EXPORT=0: off). */
    {
        const char *pi = getenv("PIC_PI_EXPORT");
        char saved[PIC_ERR_CAP];
        (void)snprintf(saved, sizeof saved, "%s", s->err);
        if (!(pi && strcmp(pi, "0") == 0) && joined[0] && pic_export_pi(s, workspace, NULL, joined) != 0) {
            fprintf(stderr, "pic: warning: Pi session file: %s\n", s->err);
        }
        (void)snprintf(s->err, sizeof s->err, "%s", saved);
    }
    { /* a request that stopped short of its answer says why, on stderr */
        sqlite3_stmt *q = NULL;
        if (rc == 0 && sqlite3_prepare_v2(s->db, "SELECT stop_reason, max_requests FROM pic_submission WHERE request_key = ?"
                                                 " AND status = 'stopped'", -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, key, -1, SQLITE_STATIC);
            if (sqlite3_step(q) == SQLITE_ROW) {
                fprintf(stderr, "pic: stopped (%s: %lld provider requests); pic ask -c continues the conversation\n",
                        (const char *)sqlite3_column_text(q, 0), (long long)sqlite3_column_int64(q, 1));
                sqlite3_finalize(q);
                return 0;
            }
        }
        sqlite3_finalize(q);
    }
    /* Streamed or sent as events already; otherwise the answer now. */
    if (rc == 0 && !json_events && !events.streamed) {
        char *answer = pic_answer_text(s, key);
        puts(answer && *answer ? answer : "(no text in the answer)");
        free(answer);
    }
    return rc;
}

/* --mode rpc: the host side of rpc.c, over ask and the model registry. */
static const char *rpc_workspace;
static int rpc_exec_seconds;

static int rpc_prompt(pic_store *s, const char *model, const char *thinking, const char *session, const char *new_id,
                      const char *text, pic_image *images, size_t n, void (*on_admitted)(void *ctx), void *ctx) {
    const char *saved = thinking_opt;
    int rc;
    thinking_opt = thinking;
    ask_new_id = new_id;
    ask_admitted = on_admitted;
    ask_admitted_ctx = ctx;
    rc = ask(s, rpc_workspace, model, NULL, rpc_exec_seconds, session, text, images, n);
    thinking_opt = saved;
    ask_new_id = NULL;
    ask_admitted = NULL;
    ask_admitted_ctx = NULL;
    return rc;
}

static int rpc_provider(pic_provider *p, const char *model, const char *thinking, char *err, size_t errcap) {
    const char *saved = thinking_opt;
    int rc;
    thinking_opt = thinking;
    rc = model_provider(p, model, NULL, rpc_workspace, err, errcap);
    thinking_opt = saved;
    if (rc == 0 && context_window >= 0) {
        p->context_window = context_window;
    }
    return rc;
}

static int rpc_key_ready(const char *model, char *provider, size_t pcap, char *err, size_t errcap) {
    pic_model m;
    int rc;
    if (pic_model_resolve(model, &m, err, errcap) != 0) {
        return 0; /* the prompt reports it */
    }
    pic_cred_model(model);
    rc = pic_cred_ready(m.provider, m.key_env, m.key_literal, err, errcap);
    (void)snprintf(provider, pcap, "%s", m.provider);
    return rc == PIC_CRED_NO_TTY ? 1 : rc;
}

static int rpc_level(const char *model, char *out, size_t cap, char *err, size_t errcap) {
    pic_model m;
    if (pic_model_resolve(model, &m, err, errcap) != 0) { /* the first prompt reports it */
        (void)snprintf(out, cap, "%s", thinking_opt ? thinking_opt : "medium");
        return 0;
    }
    return thinking_level(&m, out, cap, err, errcap);
}

/* ask [-c | --session ID] [--image PATH]... TEXT: each image read through
 * the input reader and sniffed as Pi's read does. 2 for a usage error. */
/* pic rewind [ID] --to ENTRY [--files | --conversation] [--force-partial] [--json],
 * pic rewind [ID] --undo [--force-partial] [--json], pic rewind [ID] --list.
 * 0; 3 when files were refused and nothing was done; 2 for a usage error; -1. */
static int rewind_command(pic_store *s, const char *workspace, int argc, char **argv) {
    const char *session = "latest";
    char real[PATH_MAX];
    long long to = 0;
    int mode = PIC_REWIND_BOTH, force = 0, json = 0, list = 0, undo = 0, rc;
    pic_rewind_report r;
    for (int j = 0; j < argc; j++) {
        if (strcmp(argv[j], "--to") == 0 && j + 1 < argc) {
            to = strtoll(argv[++j], NULL, 10);
        } else if (strcmp(argv[j], "--files") == 0 && mode == PIC_REWIND_BOTH) {
            mode = PIC_REWIND_FILES;
        } else if (strcmp(argv[j], "--conversation") == 0 && mode == PIC_REWIND_BOTH) {
            mode = PIC_REWIND_CONVERSATION;
        } else if (strcmp(argv[j], "--force-partial") == 0) {
            force = 1;
        } else if (strcmp(argv[j], "--json") == 0) {
            json = 1;
        } else if (strcmp(argv[j], "--list") == 0) {
            list = 1;
        } else if (strcmp(argv[j], "--undo") == 0) {
            undo = 1;
        } else if (j == 0 && argv[j][0] != '-') {
            session = argv[j];
        } else {
            return 2;
        }
    }
    if (list + undo + (to > 0) != 1 || (undo && mode != PIC_REWIND_BOTH)) {
        return 2;
    }
    if (list) {
        return pic_rewind_points(s, session, stdout);
    }
    rc = undo ? pic_rewind_undo(s, session, force, &r) : pic_rewind(s, session, to, mode, force, &r);
    if (rc == 0) {
        pic_rewind_print(&r, realpath(workspace, real) ? real : workspace, json, stdout);
        rc = r.applied ? 0 : 3;
    }
    pic_rewind_report_free(&r);
    return rc;
}

static int ask_command(pic_store *s, const char *workspace, const char *model, int exec_seconds,
                       const char *fork_from, int argc, char **argv) {
    const char *session = NULL;
    char forked_id[64];
    pic_image *images = NULL;
    char **bytes = NULL;
    size_t n = 0;
    int rc = -1, i;
    if (argc < 1) {
        return 2;
    }
    /* Validate arguments and --fork conflicts before reading images or mutating the journal. */
    for (i = 0; i < argc - 1; i++) {
        if (strcmp(argv[i], "-c") == 0 && !session) {
            session = "latest";
        } else if (strcmp(argv[i], "--session") == 0 && !session && i + 2 < argc) {
            session = argv[++i];
        } else if (strcmp(argv[i], "--session-id") == 0 && !session && i + 2 < argc && valid_session_id(argv[i + 1])) {
            ask_new_id = argv[++i]; /* the terminal's first request under --session-id */
        } else if (strcmp(argv[i], "--image") == 0 && i + 2 < argc) {
            i++;
        } else {
            return 2;
        }
    }
    if (fork_from && (session || ask_new_id)) {
        fputs("pic: --fork cannot be combined with -c, --session or --session-id\n", stderr);
        return 126;
    }
    if (!(images = calloc((size_t)argc, sizeof *images)) || !(bytes = calloc((size_t)argc, sizeof *bytes))) {
        free(images);
        return -1;
    }
    for (i = 0; i < argc - 1; i++) {
        if (strcmp(argv[i], "--session") == 0 || strcmp(argv[i], "--session-id") == 0) {
            i++;
        } else if (strcmp(argv[i], "--image") == 0) {
            const char *path = argv[++i];
            size_t len = 0;
            if (!(bytes[n] = pic_input_read(path, 256u << 20, 0, &len, NULL))) {
                (void)snprintf(s->err, sizeof s->err, "cannot read image %s: %s", path, strerror(errno));
                goto done;
            }
            images[n].data = (const unsigned char *)bytes[n];
            images[n].len = len;
            images[n].mime = NULL; /* whatever the data is */
            n++;
            {
                int blocked = pic_settings_bool("images.blockImages");
                int auto_resize = pic_settings_bool("images.autoResize");
                if (!blocked) {
                    char why[160];
                    int bad = pic_image_inspect(&images[n - 1], NULL, why, sizeof why);
                    if (bad == PIC_IMAGE_OK && !auto_resize) {
                        bad = pic_image_fit(&images[n - 1], why, sizeof why);
                    }
                    if (bad != PIC_IMAGE_OK && bad != PIC_IMAGE_UNSUPPORTED) {
                        (void)snprintf(s->err, sizeof s->err, "image %s: %s", path, why);
                        goto done;
                    }
                }
            }
        }
    }
    if (fork_from) {
        if (pic_fork(s, fork_from, 0, forked_id, sizeof forked_id) != 0) {
            goto done;
        }
        if (name_opt) {
            if (pic_session_name(s, forked_id, name_opt) != 0) {
                goto done;
            }
            name_opt = NULL;
        }
        session = forked_id;
    }
    if (resume_choice(s, session, &model) != 0) {
        rc = 125; /* said */
        goto done;
    }
    rc = ask(s, workspace, model, NULL, exec_seconds, session, argv[argc - 1], images, n);
done:
    for (size_t k = 0; k < n; k++) {
        free(bytes[k]);
    }
    free(bytes);
    free(images);
    return rc;
}

/* -p / --print, Pi's print mode: the messages and @files from the command
 * line, then run them as ask does. */
static int print_mode;
static char *print_messages[256];
static size_t print_nmessages;
static char *print_files[256];
static size_t print_nfiles;

static int print_add(char **list, size_t *n, char *arg) {
    if (*n >= 256) {
        fputs("pic: too many arguments\n", stderr);
        return -1;
    }
    list[(*n)++] = arg;
    return 0;
}

/* Piped stdin, trimmed as Pi's readPipedStdin does; NULL when stdin is a
 * terminal or holds only whitespace. */
static char *read_piped_stdin(void) {
    size_t len = 0, cap = 4096, start = 0;
    char *buf = malloc(cap);
    if (!buf || isatty(STDIN_FILENO)) {
        free(buf);
        return NULL;
    }
    for (;;) {
        ssize_t n;
        if (len + 1 >= cap) {
            char *bigger = realloc(buf, cap * 2);
            if (!bigger) {
                free(buf);
                return NULL;
            }
            buf = bigger;
            cap *= 2;
        }
        n = read(STDIN_FILENO, buf + len, cap - len - 1);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        len += (size_t)n;
    }
    while (len > 0 && isspace((unsigned char)buf[len - 1])) {
        len--;
    }
    while (start < len && isspace((unsigned char)buf[start])) {
        start++;
    }
    if (start == len) {
        free(buf);
        return NULL;
    }
    {
        char *clean = pic_utf8_sanitize(buf + start, len - start, NULL);
        free(buf);
        return clean;
    }
}

static int grow_text(char **buf, size_t *len, size_t *cap, const char *s, size_t n) {
    if (*len + n + 1 > *cap) {
        size_t c = *cap ? *cap : 4096;
        char *p;
        while (c < *len + n + 1) {
            c *= 2;
        }
        if (!(p = realloc(*buf, c))) {
            return -1;
        }
        *buf = p;
        *cap = c;
    }
    memcpy(*buf + *len, s, n);
    *len += n;
    (*buf)[*len] = '\0';
    return 0;
}

/* Pi's processFileArguments: each file as <file name="PATH">, its text
 * between newlines, or for an image the empty tag and the image attached.
 * Empty files are skipped; a file that cannot be read ends the run. */
static int attach_files(const char *workspace, char **text, size_t *len, size_t *cap, pic_image *images, char **bytes,
                        size_t *nimages) {
    char real[PATH_MAX];
    const char *base = realpath(workspace, real) ? real : workspace;
    for (size_t k = 0; k < print_nfiles; k++) {
        const char *arg = print_files[k], *home = getenv("HOME");
        char path[PATH_MAX], *data;
        size_t n = 0;
        int ok;
        if (arg[0] == '/') {
            ok = snprintf(path, sizeof path, "%s", arg) < (int)sizeof path;
        } else if (arg[0] == '~' && (arg[1] == '/' || !arg[1]) && home) {
            ok = snprintf(path, sizeof path, "%s%s", home, arg + 1) < (int)sizeof path;
        } else {
            ok = snprintf(path, sizeof path, "%s/%s", base, arg) < (int)sizeof path;
        }
        if (!ok) {
            fprintf(stderr, "pic: Error: File not found: %s\n", arg);
            return -1;
        }
        if (!(data = pic_input_read(path, 256u << 20, 0, &n, NULL))) {
            if (errno == ENOENT) {
                fprintf(stderr, "pic: Error: File not found: %s\n", path);
            } else {
                fprintf(stderr, "pic: Error: Could not read file %s: %s\n", path, strerror(errno));
            }
            return -1;
        }
        if (n == 0) {
            free(data);
            continue;
        }
        if (pic_image_sniff((const unsigned char *)data, n < 4100 ? n : 4100)) {
            if (pic_settings_bool("images.blockImages")) {
                free(data);
                ok = grow_text(text, len, cap, "<file name=\"", 12) == 0 &&
                     grow_text(text, len, cap, path, strlen(path)) == 0 && grow_text(text, len, cap, "\">", 2) == 0 &&
                     grow_text(text, len, cap, PIC_IMAGE_BLOCKED, strlen(PIC_IMAGE_BLOCKED)) == 0 &&
                     grow_text(text, len, cap, "</file>\n", 8) == 0;
            } else {
                pic_image_result res;
                int prc = pic_image_process((const unsigned char *)data, n, NULL,
                                            pic_settings_bool("images.autoResize"), &res, NULL, 0);
                if (prc != PIC_IMAGE_OK) {
                    const char *note = pic_image_note(prc);
                    free(data);
                    ok = grow_text(text, len, cap, "<file name=\"", 12) == 0 &&
                         grow_text(text, len, cap, path, strlen(path)) == 0 &&
                         grow_text(text, len, cap, "\">", 2) == 0 &&
                         grow_text(text, len, cap, note, strlen(note)) == 0 &&
                         grow_text(text, len, cap, "</file>\n", 8) == 0;
                } else {
                    if (res.owned) {
                        free(data);
                        bytes[*nimages] = (char *)res.owned;
                        res.owned = NULL;
                    } else {
                        bytes[*nimages] = data;
                    }
                    images[*nimages].data = (const unsigned char *)bytes[*nimages];
                    images[*nimages].len = res.len;
                    images[*nimages].mime = res.mime;
                    images[*nimages].width = res.width;
                    images[*nimages].height = res.height;
                    (*nimages)++;
                    ok = grow_text(text, len, cap, "<file name=\"", 12) == 0 &&
                         grow_text(text, len, cap, path, strlen(path)) == 0 &&
                         grow_text(text, len, cap, "\">", 2) == 0 &&
                         (!res.hint[0] || grow_text(text, len, cap, res.hint, strlen(res.hint)) == 0) &&
                         grow_text(text, len, cap, "</file>\n", 8) == 0;
                    pic_image_result_free(&res);
                }
            }
        } else {
            const char *body = n >= 3 && memcmp(data, "\xEF\xBB\xBF", 3) == 0 ? data + 3 : data;
            size_t body_len = n - (size_t)(body - data), clean_len = 0;
            char *clean = pic_utf8_sanitize(body, body_len, &clean_len);
            free(data);
            if (!clean) {
                fputs("pic: out of memory\n", stderr);
                return -1;
            }
            ok = grow_text(text, len, cap, "<file name=\"", 12) == 0 && grow_text(text, len, cap, path, strlen(path)) == 0 &&
                 grow_text(text, len, cap, "\">\n", 3) == 0 && grow_text(text, len, cap, clean, clean_len) == 0 &&
                 grow_text(text, len, cap, "\n</file>\n", 9) == 0;
            free(clean);
        }
        if (!ok) {
            fputs("pic: out of memory\n", stderr);
            return -1;
        }
    }
    return 0;
}

/* pic submit KEY TEXT [--session ID | --new-session ID] [--images FILE] (ARGV[0] is "submit"). */
static int submit_args(int argc, char **argv) {
    int at = 3;
    if (argc >= at + 2 && (strcmp(argv[at], "--session") == 0 || strcmp(argv[at], "--new-session") == 0)) {
        at += 2;
    }
    if (argc >= at + 2 && strcmp(argv[at], "--images") == 0) {
        at += 2;
    }
    return argc == at;
}

/* pic -p: stdin, the @files and the first message make one prompt, joined as
 * Pi's buildInitialMessage joins them (no separator); each further message
 * continues the conversation. Nothing to send is not an error, as in Pi. */
static int print_command(pic_store *s, const char *workspace, const char *model, int exec_seconds,
                         const char *fork_from, const char *session) {
    pic_image images[256];
    char *bytes[256], *text = NULL, *stdin_text = main_commands ? NULL : read_piped_stdin();
    char forked_id[64];
    size_t len = 0, cap = 0, nimages = 0, first = 0;
    int rc = 0;
    memset(images, 0, sizeof images);
    memset(bytes, 0, sizeof bytes);
    if (stdin_text && grow_text(&text, &len, &cap, stdin_text, strlen(stdin_text)) != 0) {
        rc = -1;
    }
    free(stdin_text);
    if (rc == 0 && attach_files(workspace, &text, &len, &cap, images, bytes, &nimages) != 0) {
        rc = 125; /* already reported on stderr: exit 1 without the journal's message */
    }
    if (rc == 0 && print_nmessages > 0) {
        first = 1;
        rc = grow_text(&text, &len, &cap, print_messages[0], strlen(print_messages[0]));
    }
    if (rc == 0 && fork_from) {
        if (pic_fork(s, fork_from, 0, forked_id, sizeof forked_id) != 0) {
            rc = -1;
        } else {
            if (name_opt) {
                rc = pic_session_name(s, forked_id, name_opt);
                name_opt = NULL;
            }
            session = forked_id;
        }
    }
    if (rc == 0 && resume_choice(s, session, &model) != 0) {
        rc = 125; /* said */
    }
    if (rc == 0 && text) {
        rc = ask(s, workspace, model, NULL, exec_seconds, session, text, images, nimages);
    } else if (rc == 0 && session && name_opt) {
        rc = pic_session_name(s, session, name_opt);
        name_opt = NULL;
    }
    for (size_t k = first; rc == 0 && k < print_nmessages; k++) {
        rc = ask(s, workspace, model, NULL, exec_seconds, "latest", print_messages[k], NULL, 0);
    }
    for (size_t k = 0; k < nimages; k++) {
        free(bytes[k]);
    }
    free(text);
    return rc;
}

/* Whether CMD ("/name") names a prompt template, or ("/skill:name") a skill. */
static int is_template(const char *workspace, const char *cmd) {
    pic_prompts p;
    int found = 0;
    if (strncmp(cmd, "/skill:", 7) == 0) {
        if (pic_settings_bool("enableSkillCommands")) {
            pic_skills k;
            if (load_skills(&k, workspace, NULL) == 0) {
                found = pic_skills_find(&k, cmd + 7) != NULL;
                pic_skills_free(&k);
            }
        }
        return found;
    }
    if (load_prompts(&p, workspace) == 0) {
        found = pic_prompts_find(&p, cmd + 1) != NULL;
        pic_prompts_free(&p);
    }
    return found;
}

static const char repl_help[] =
    "Type a message to continue the conversation (a line ending in \\ continues on the next).\n"
    "  /new                 start a new conversation\n"
    "  /resume ID           continue another conversation (/sessions lists them)\n"
    "  /sessions            list conversations\n"
    "  /log                 this conversation so far\n"
    "  /name NAME           name this conversation\n"
    "  /fork [ENTRY]        branch this conversation (from ENTRY, see /log)\n"
    "  /compact [FOCUS]     summarize the history now\n"
    "  /model [NAME]        show or change the model (provider/model)\n"
    "  /NAME [ARGS]         a prompt template (pic prompts lists them)\n"
    "  /skill:NAME [ARGS]   a skill (pic skills lists them)\n"
    "  /help  /quit         Ctrl-C cancels a running reply; Ctrl-D quits\n";

/* Reads one message: lines ending in a backslash continue it. NULL at EOF;
 * an empty string after a Ctrl-C at the prompt. */
static char *read_input(void) {
    char line[8192], *all = NULL;
    size_t len = 0;
    for (;;) {
        size_t n;
        char *grown;
        fputs(all ? ". " : "> ", stdout);
        fflush(stdout);
        if (!fgets(line, sizeof line, stdin)) {
            if (ferror(stdin) && errno == EINTR) {
                clearerr(stdin);
                pic_interrupt_reset();
                fputc('\n', stdout);
                free(all);
                all = malloc(1);
                if (all) {
                    all[0] = '\0';
                }
                return all;
            }
            if (all) {
                return all; /* EOF after a continued line: send what there is */
            }
            return NULL;
        }
        n = strcspn(line, "\n");
        line[n] = '\0';
        grown = realloc(all, len + n + 2);
        if (!grown) {
            free(all);
            return NULL;
        }
        all = grown;
        memcpy(all + len, line, n + 1);
        len += n;
        if (n > 0 && line[n - 1] == '\\') {
            all[len - 1] = '\n';
            all[len] = '\0';
            continue;
        }
        return all;
    }
}

/* SessionEnd for the conversations this process started (the line mode,
 * which opens the journal only while it handles an input). */
static void end_conversations(const char *db, const char *reason) {
    pic_store s;
    if (!hooks) {
        return;
    }
    if (open_store(&s, db) != 0 || pic_hooks_end_owned(&s, reason) != 0) {
        fprintf(stderr, "pic: warning: SessionEnd hooks: %s\n", s.err);
    }
    pic_close(&s);
}

/* pic with no command, in a terminal: a prompt that continues one
 * conversation. The journal is open only while an input is handled, so
 * other pic commands can use it between messages. */
static int repl(const char *db, const char *workspace, const char *model, int exec_seconds, const char *resume) {
    char current[64] = "", modelbuf[128];
    char *in;
    pic_store_role("pic chat", 0);
    (void)snprintf(modelbuf, sizeof modelbuf, "%s", model);
    quiet = 1;
    catch_interrupt();
    if (resume) { /* -c: the latest conversation; --session ID: that one */
        pic_store s;
        int rc = open_store(&s, db) != 0 ? -1 : pic_session_resolve(&s, resume, current, sizeof current);
        if (rc != 0) {
            fprintf(stderr, "pic: %s\n", s.err);
        }
        pic_close(&s);
        if (rc != 0) {
            return 1;
        }
    }
    printf("pic: %s in %s, %s%s (/help for commands)\n", modelbuf, workspace, current[0] ? "continuing " : "a new conversation",
           current);
    while ((in = read_input()) != NULL) {
        char *cmd = in, *arg;
        pic_store s;
        int rc = 0;
        while (*cmd == ' ' || *cmd == '\t') {
            cmd++;
        }
        if (!*cmd) {
            free(in);
            continue;
        }
        arg = cmd[0] == '/' ? cmd + strcspn(cmd, " \t") : NULL;
        if (arg) {
            if (*arg) {
                *arg++ = '\0';
            }
            while (*arg == ' ' || *arg == '\t') {
                arg++;
            }
        }
        if (arg && (strcmp(cmd, "/quit") == 0 || strcmp(cmd, "/exit") == 0)) {
            free(in);
            break;
        }
        if (arg && strcmp(cmd, "/help") == 0) {
            fputs(repl_help, stdout);
            free(in);
            continue;
        }
        if (arg && strcmp(cmd, "/new") == 0) {
            end_conversations(db, "clear");
            current[0] = '\0';
            puts("pic: the next message starts a new conversation");
            free(in);
            continue;
        }
        if (arg && strcmp(cmd, "/model") == 0) {
            pic_model m;
            char err[PIC_ERR_CAP];
            if (*arg && pic_model_resolve(arg, &m, err, sizeof err) != 0) {
                fprintf(stderr, "pic: %s\n", err);
            } else if (*arg) {
                (void)snprintf(modelbuf, sizeof modelbuf, "%s", arg);
            }
            printf("pic: model %s\n", modelbuf);
            free(in);
            continue;
        }
        if (open_store(&s, db) != 0) {
            fprintf(stderr, "pic: %s\n", s.err);
            pic_close(&s);
            free(in);
            continue;
        }
        if (!arg) {
            last_session[0] = '\0';
            rc = ask(&s, workspace, modelbuf, NULL, exec_seconds, current[0] ? current : NULL, in, NULL, 0);
            if (last_session[0] && strcmp(last_session, current) != 0) {
                (void)snprintf(current, sizeof current, "%s", last_session);
            }
        } else if (strcmp(cmd, "/sessions") == 0) {
            rc = pic_sessions(&s, 0, stdout);
        } else if (strcmp(cmd, "/log") == 0) {
            rc = pic_session_log(&s, *arg ? arg : current[0] ? current : "latest", stdout);
        } else if (strcmp(cmd, "/resume") == 0 && *arg) {
            char id[64];
            rc = pic_session_resolve(&s, arg, id, sizeof id);
            if (rc == 0 && strcmp(id, current) != 0 && hooks) {
                rc = pic_hooks_end_owned(&s, "other");
            }
            if (rc == 0) {
                (void)snprintf(current, sizeof current, "%s", id);
                printf("pic: now in %s\n", id);
            }
        } else if (strcmp(cmd, "/name") == 0 && *arg && current[0]) {
            rc = pic_session_name(&s, current, arg);
        } else if (strcmp(cmd, "/fork") == 0 && current[0]) {
            char made[64];
            rc = pic_fork(&s, current, *arg ? strtoll(arg, NULL, 10) : 0, made, sizeof made);
            if (rc == 0 && hooks) {
                rc = pic_hooks_end_owned(&s, "other");
            }
            if (rc == 0) {
                (void)snprintf(current, sizeof current, "%s", made);
                printf("pic: now in %s, a fork\n", made);
            }
        } else if (strcmp(cmd, "/compact") == 0 && current[0]) {
            char id[64];
            rc = pic_compact_request(&s, current, *arg ? arg : NULL, id, sizeof id);
            if (rc == 0) {
                puts("pic: the history is summarized before the next message");
            }
        } else if (strcmp(cmd, "/sessions") != 0 && strcmp(cmd, "/log") != 0 && strcmp(cmd, "/resume") != 0 &&
                   strcmp(cmd, "/name") != 0 && strcmp(cmd, "/fork") != 0 && strcmp(cmd, "/compact") != 0) {
            size_t cap = strlen(cmd) + strlen(arg) + 2;
            int skill_literal = strncmp(cmd, "/skill:", 7) == 0 && !pic_settings_bool("enableSkillCommands");
            char *line = (is_template(workspace, cmd) || skill_literal) ? malloc(cap) : NULL;
            if (line) { /* a prompt template, or a literal /skill: message when skill commands are off */
                (void)snprintf(line, cap, *arg ? "%s %s" : "%s", cmd, arg);
                last_session[0] = '\0';
                rc = ask(&s, workspace, modelbuf, NULL, exec_seconds, current[0] ? current : NULL, line, NULL, 0);
                if (last_session[0] && strcmp(last_session, current) != 0) {
                    (void)snprintf(current, sizeof current, "%s", last_session);
                }
                free(line);
            } else {
                fprintf(stderr, "pic: unknown command %s (/help lists them)\n", cmd);
                rc = 0;
            }
        } else {
            fprintf(stderr, "pic: %s needs %s (/help)\n", cmd,
                    current[0] || strcmp(cmd, "/resume") == 0 || strcmp(cmd, "/name") == 0 ? "an argument"
                                                                                           : "a conversation first");
        }
        if (rc != 0) {
            fprintf(stderr, "pic: %s\n", s.err);
        }
        pic_close(&s);
        free(in);
    }
    if (!in) {
        fputc('\n', stdout);
    }
    end_conversations(db, "prompt_input_exit");
    return 0;
}

/* pic bash: see bash.c. */
static int bash_live_json(pic_store *s, const char *text) {
    sqlite3_stmt *q = NULL;
    if (sqlite3_prepare_v2(s->db, "SELECT json_object('type', 'bash_execution_update', 'output', ?1)", -1, &q, NULL) ==
        SQLITE_OK) {
        sqlite3_bind_text(q, 1, text, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            pic_ev_line(s, (const char *)sqlite3_column_text(q, 0));
        }
    }
    sqlite3_finalize(q);
    return 0;
}

static pic_store *bash_store;
static void main_bash_live(void *ctx, const char *text) {
    (void)ctx;
    (void)bash_live_json(bash_store, text);
}

static int bash_command(pic_store *s, const char *workspace, int exec_seconds, int argc, char **argv, int *status) {
    const char *session = NULL, *command = NULL;
    int exclude = 0;
    char joined[64] = "";
    pic_bash_msg m;
    int rc;
    for (int j = 0; j < argc; j++) {
        if (strcmp(argv[j], "--no-context") == 0) {
            exclude = 1;
        } else if (strcmp(argv[j], "-c") == 0) {
            session = "latest";
        } else if (strcmp(argv[j], "--session") == 0 && j + 1 < argc) {
            session = argv[++j];
        } else if (!command) {
            command = argv[j];
        } else {
            goto usage_err;
        }
    }
    if (!command || !command[0]) {
        goto usage_err;
    }
    if (json_events) {
        pic_events_init(&events, stdout, stderr, 1, 0);
        s->events = &events;
    }
    bash_store = s;
    catch_interrupt();
    rc = pic_bash_run(s, workspace, session, command, exclude, exec_seconds, json_events ? main_bash_live : NULL, NULL, &m,
                      joined, sizeof joined);
    if (rc != 0) {
        return rc;
    }
    {
        const char *pi = getenv("PIC_PI_EXPORT");
        char saved[PIC_ERR_CAP];
        (void)snprintf(saved, sizeof saved, "%s", s->err);
        if (!(pi && strcmp(pi, "0") == 0) && pic_export_pi(s, workspace, NULL, joined) != 0) {
            fprintf(stderr, "pic: warning: Pi session file: %s\n", s->err);
        }
        (void)snprintf(s->err, sizeof s->err, "%s", saved);
    }
    if (json_events) {
        sqlite3_stmt *q = NULL;
        if (sqlite3_prepare_v2(s->db,
                               "SELECT json_patch('{}', json_object('type', 'response', 'command', 'bash', 'success', json('true'),"
                               " 'data', json_object('output', ?1, 'exitCode', CASE WHEN ?2 THEN ?3 END,"
                               " 'cancelled', json(iif(?4, 'true', 'false')), 'truncated', json(iif(?5, 'true', 'false')),"
                               " 'conversation', ?6)))",
                               -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, m.output, -1, SQLITE_STATIC);
            sqlite3_bind_int(q, 2, m.has_exit);
            sqlite3_bind_int(q, 3, m.exit_code);
            sqlite3_bind_int(q, 4, m.cancelled);
            sqlite3_bind_int(q, 5, m.truncated);
            sqlite3_bind_text(q, 6, joined, -1, SQLITE_STATIC);
            if (sqlite3_step(q) == SQLITE_ROW) {
                pic_ev_line(s, (const char *)sqlite3_column_text(q, 0));
            }
        }
        sqlite3_finalize(q);
    } else {
        if (m.output[0]) {
            puts(m.output);
        }
        if (!session) {
            fprintf(stderr, "pic: conversation %s\n", joined);
        }
    }
    *status = m.cancelled ? 130 : m.has_exit ? m.exit_code & 0xff : 1;
    free((void *)(uintptr_t)m.output);
    return 0;
usage_err:
    (void)snprintf(s->err, sizeof s->err, "usage: pic bash [--no-context] [-c | --session ID] COMMAND");
    return -1;
}

/* Pi's tool selection options: --no-tools (-nt) 1, --no-builtin-tools (-nbt) 2 and --no-mcp 3
 * take no value; --tools (-t) 1 and --exclude-tools (-xt) 2 take a comma list. */
static int tool_switch(const char *a) {
    return strcmp(a, "--no-tools") == 0 || strcmp(a, "-nt") == 0 ? 1
           : strcmp(a, "--no-builtin-tools") == 0 || strcmp(a, "-nbt") == 0 ? 2
           : strcmp(a, "--no-mcp") == 0                                     ? 3
           : strcmp(a, "--strict-mcp-config") == 0                          ? 4
                                                                             : 0;
}

/* -r, --resume and --no-session take no value. */
static int session_switch(const char *a) {
    return strcmp(a, "-r") == 0 || strcmp(a, "--resume") == 0 || strcmp(a, "--no-session") == 0;
}

/* Per-run boolean switches: 1 --offline, 2 --approve/-a, 3 --no-approve/-na,
 * 4 --no-skills/-ns, 5 --no-prompt-templates/-np, 6 --no-context-files/-nc,
 * 7 --no-themes, 8 --verbose. */
static int run_switch(const char *a) {
    return strcmp(a, "--offline") == 0                                         ? 1
           : strcmp(a, "--approve") == 0 || strcmp(a, "-a") == 0               ? 2
           : strcmp(a, "--no-approve") == 0 || strcmp(a, "-na") == 0           ? 3
           : strcmp(a, "--no-skills") == 0 || strcmp(a, "-ns") == 0            ? 4
           : strcmp(a, "--no-prompt-templates") == 0 || strcmp(a, "-np") == 0  ? 5
           : strcmp(a, "--no-context-files") == 0 || strcmp(a, "-nc") == 0     ? 6
           : strcmp(a, "--no-themes") == 0                                     ? 7
           : strcmp(a, "--verbose") == 0                                       ? 8
                                                                               : 0;
}

/* Trims ASCII whitespace from RAW into OUT; returns 1 when non-empty, 0 when empty. */
static int trim_name(const char *raw, char *out, size_t cap) {
    size_t len;
    if (!raw || cap == 0) {
        return 0;
    }
    while (*raw && isspace((unsigned char)*raw)) {
        raw++;
    }
    len = strlen(raw);
    while (len > 0 && isspace((unsigned char)raw[len - 1])) {
        len--;
    }
    if (len == 0) {
        return 0;
    }
    if (len >= cap) {
        len = cap - 1;
    }
    memcpy(out, raw, len);
    out[len] = '\0';
    return 1;
}

/* Resolves a CLI resource path (--skill, --prompt-template) without following
 * symlinks: expands ~/, prepends cwd for relative paths, strips trailing /. */
static int resolve_cli_path(const char *raw, char *out, size_t cap) {
    const char *home = getenv("HOME");
    char cwd[PATH_MAX];
    size_t len;
    if (!raw || !*raw) {
        return -1;
    }
    if (raw[0] == '/') {
        if (snprintf(out, cap, "%s", raw) >= (int)cap) {
            return -1;
        }
    } else if (raw[0] == '~' && (raw[1] == '/' || !raw[1]) && home && *home) {
        if (snprintf(out, cap, "%s%s", home, raw + 1) >= (int)cap) {
            return -1;
        }
    } else if (getcwd(cwd, sizeof cwd)) {
        const char *rel = strncmp(raw, "./", 2) == 0 ? raw + 2 : raw;
        if (snprintf(out, cap, "%s/%s", cwd, rel) >= (int)cap) {
            return -1;
        }
    } else if (snprintf(out, cap, "%s", raw) >= (int)cap) {
        return -1;
    }
    len = strlen(out);
    while (len > 1 && out[len - 1] == '/') {
        out[--len] = '\0';
    }
    return 0;
}

/* Splits comma-separated model patterns from ARG into OUT (up to MAX),
 * storing NUL-terminated copies in BUF. 0, or -1 if full. */
static int add_model_patterns(const char *arg, const char **out, size_t *n, size_t max, char *buf, size_t *used,
                              size_t cap) {
    const char *p = arg;
    for (;;) {
        const char *comma = strchr(p, ','), *end = comma ? comma : p + strlen(p);
        while (p < end && isspace((unsigned char)*p)) {
            p++;
        }
        while (end > p && isspace((unsigned char)end[-1])) {
            end--;
        }
        if (end > p) {
            size_t len = (size_t)(end - p);
            if (*n >= max || *used + len + 1 > cap) {
                return -1;
            }
            memcpy(buf + *used, p, len);
            buf[*used + len] = '\0';
            out[(*n)++] = buf + *used;
            *used += len + 1;
        }
        if (!comma) {
            break;
        }
        p = comma + 1;
    }
    return 0;
}

/* Pi's assertValidSessionId: alphanumeric ends, alphanumerics . _ - between. */
static int valid_session_id(const char *id) {
    size_t n = strlen(id);
    if (n == 0 || n > 63 || !isalnum((unsigned char)id[0]) || !isalnum((unsigned char)id[n - 1])) {
        return 0;
    }
    for (size_t k = 0; k < n; k++) {
        if (!isalnum((unsigned char)id[k]) && id[k] != '.' && id[k] != '_' && id[k] != '-') {
            return 0;
        }
    }
    return 1;
}

/* Whether a conversation has exactly this id (a prefix does not count). */
static int session_id_exists(pic_store *s, const char *id) {
    sqlite3_stmt *q = NULL;
    int found = 0;
    if (sqlite3_prepare_v2(s->db, "SELECT 1 FROM pic_session WHERE id = ?", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, id, -1, SQLITE_STATIC);
        found = sqlite3_step(q) == SQLITE_ROW;
    }
    sqlite3_finalize(q);
    return found;
}

/* --no-session: the journal is a directory of its own under the temporary
 * directory, removed at exit. Its name marks it, so the workspace's record of
 * its journal (picu_workspace) is left alone. */
#define NOSESSION_MARK "/pic-nosession."
static char nosession_dir[PATH_MAX];

static void remove_tree(const char *path) {
    DIR *d = opendir(path);
    struct dirent *e;
    char child[PATH_MAX + 300];
    while (d && (e = readdir(d))) {
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) {
            (void)snprintf(child, sizeof child, "%s/%s", path, e->d_name);
            if (unlink(child) != 0) { /* a directory: the journal's lease files live in one */
                remove_tree(child);
            }
        }
    }
    if (d) {
        (void)closedir(d);
    }
    (void)rmdir(path);
}

static void nosession_cleanup(void) { remove_tree(nosession_dir); }

static int nosession_db(char *out, size_t cap) {
    const char *tmp = getenv("TMPDIR");
    if (snprintf(nosession_dir, sizeof nosession_dir, "%s" NOSESSION_MARK "XXXXXX", tmp && *tmp ? tmp : "/tmp") >=
            (int)sizeof nosession_dir ||
        !mkdtemp(nosession_dir) || snprintf(out, cap, "%s/journal.sqlite", nosession_dir) >= (int)cap) {
        return -1;
    }
    (void)atexit(nosession_cleanup);
    return 0;
}

static int tool_option(const char *a) {
    return strcmp(a, "--tools") == 0 || strcmp(a, "-t") == 0 ? 1 : strcmp(a, "--exclude-tools") == 0 || strcmp(a, "-xt") == 0 ? 2 : 0;
}

/* ---- RPC: the keys (pic additions; Pi has one credential per provider) ---- */

static void rpc_keys_str(sqlite3_str *out, const char *v) {
    sqlite3_str_appendchar(out, 1, '"');
    for (; v && *v; v++) {
        unsigned char c = (unsigned char)*v;
        if (c == '"' || c == '\\') {
            sqlite3_str_appendf(out, "\\%c", c);
        } else if (c < 0x20) {
            sqlite3_str_appendf(out, "\\u%04x", c);
        } else {
            sqlite3_str_appendchar(out, 1, (char)c);
        }
    }
    sqlite3_str_appendchar(out, 1, '"');
}

typedef struct {
    sqlite3_str *out;
    const char *only;
    int n;
    long long now;
    pic_cred_spend *spend;
    int nspend;
} rpc_keys;

/* MS as an RFC 3339 time in UTC, into out. */
static void iso_ms(long long ms, char *out, size_t cap) {
    time_t t = (time_t)(ms / 1000);
    struct tm tm;
    if (!gmtime_r(&t, &tm) || strftime(out, cap, "%Y-%m-%dT%H:%M:%SZ", &tm) == 0) {
        out[0] = '\0';
    }
}

/* keyExpiryWarnDays: how many days ahead an expiry is warned of (default 7). */
static long expiry_warn_days(void) {
    char *v = setting("keyExpiryWarnDays");
    long d = v && *v ? strtol(v, NULL, 10) : 7;
    free(v);
    return d >= 0 ? d : 7;
}

/* The credential named NAME's expiry, quota windows, budget cap, local spend, and what is left, appended to O. */
static void key_extra_json(sqlite3_str *o, const char *name, const pic_key_health *h, const pic_cred_spend *sp,
                           long long now) {
    long long exp = 0, rotated = 0, as_of = h->probed_ms > h->checked_ms ? h->probed_ms : h->checked_ms;
    char src[16], iso[40], bper[16] = "";
    double bamt = 0.0;
    if (pic_cred_expiry_of(name, &exp, src, sizeof src, &rotated)) {
        long long left = exp - now;
        iso_ms(exp, iso, sizeof iso);
        sqlite3_str_appendf(o, ",\"expires_at\":\"%s\",\"days_left\":%lld,\"expiry_source\":\"%s\",\"expired\":%s", iso,
                            left > 0 ? (left + 86399999LL) / 86400000LL : 0, src, left <= 0 ? "true" : "false");
    }
    if (rotated) {
        iso_ms(rotated, iso, sizeof iso);
        sqlite3_str_appendf(o, ",\"rotated_at\":\"%s\"", iso);
    }
    if (as_of) { /* what is left, with where it came from and how old it is */
        iso_ms(as_of, iso, sizeof iso);
        if (h->has_remaining) {
            sqlite3_str_appendf(o, ",\"left\":{\"kind\":\"money\",\"amount\":%.2f,\"currency\":", h->remaining);
            rpc_keys_str(o, h->currency[0] ? h->currency : "$");
        } else {
            sqlite3_str_appendall(o, ",\"left\":{\"kind\":\"none\"");
        }
        sqlite3_str_appendf(o, ",\"source\":\"%s\",\"as_of\":\"%s\",\"stale\":%s}", h->probed_ms >= h->checked_ms ? "check" : "reply",
                            iso, now - as_of > 600000LL ? "true" : "false");
    }
    if (h->has_windows) {
        pic_quota_window wins[PIC_QUOTA_MAX_WINDOWS];
        char clean[PIC_CRED_WINDOWS_CAP];
        int nw = pic_cred_windows_decode(h->windows_json, wins, PIC_QUOTA_MAX_WINDOWS);
        if (nw > 0 && pic_keyhealth_encode_windows(wins, nw, clean, sizeof clean) > 0) {
            sqlite3_str_appendf(o, ",\"windows\":%s", clean);
        }
    }
    if (pic_cred_budget_of(name, &bamt, bper, sizeof bper)) {
        const char *norm_per = strcmp(bper, "total") == 0 ? "total" : "monthly";
        double spent = sp ? (strcmp(norm_per, "total") == 0 ? sp->cost_total : sp->cost_month) : 0.0;
        double rem = bamt > spent ? bamt - spent : 0.0;
        sqlite3_str_appendf(o, ",\"budget\":{\"amount\":%.2f,\"period\":\"%s\",\"spent\":%.2f,\"remaining\":%.2f,\"exceeded\":%s}",
                            bamt, norm_per, spent, rem, spent >= bamt ? "true" : "false");
    }
    if (sp) {
        sqlite3_str_appendf(o,
                            ",\"spend\":{\"cost_30d\":%.2f,\"cost_month\":%.2f,\"cost_total\":%.2f,"
                            "\"turns_7d\":%lld,\"turns_30d\":%lld,\"turns_total\":%lld}",
                            sp->cost_30d, sp->cost_month, sp->cost_total, sp->turns_7d, sp->turns_30d, sp->turns_total);
    }
}

static int rpc_key_entry(void *ctx, const pic_cred_entry *e) {
    rpc_keys *k = ctx;
    pic_key_health h;
    (void)pic_cred_health_of(e->name, &h);
    sqlite3_str_appendall(k->out, k->n++ ? ",{\"provider\":" : "{\"provider\":");
    rpc_keys_str(k->out, e->provider);
    sqlite3_str_appendall(k->out, ",\"label\":");
    rpc_keys_str(k->out, e->label);
    sqlite3_str_appendall(k->out, ",\"kind\":");
    rpc_keys_str(k->out, e->kind);
    sqlite3_str_appendf(k->out, ",\"active\":%s,\"state\":", e->active ? "true" : "false");
    rpc_keys_str(k->out, pic_key_state_name(h.state));
    if (h.status) {
        sqlite3_str_appendf(k->out, ",\"status\":%d", h.status);
    }
    if (h.until_ms) {
        sqlite3_str_appendf(k->out, ",\"until\":%lld", h.until_ms);
    }
    if (h.checked_ms) {
        sqlite3_str_appendf(k->out, ",\"checked\":%lld", h.checked_ms);
    }
    if (h.has_remaining) {
        sqlite3_str_appendf(k->out, ",\"remaining\":%.2f,\"currency\":", h.remaining);
        rpc_keys_str(k->out, h.currency[0] ? h.currency : "$");
    }
    if (h.probed_ms) {
        sqlite3_str_appendf(k->out, ",\"probed\":%lld", h.probed_ms);
    }
    if (e->env) {
        sqlite3_str_appendall(k->out, ",\"env\":");
        rpc_keys_str(k->out, e->env);
    }
    if (h.reason[0]) {
        sqlite3_str_appendall(k->out, ",\"reason\":");
        rpc_keys_str(k->out, h.reason);
    }
    key_extra_json(k->out, e->name, &h, pic_cred_spend_find(k->spend, k->nspend, e->name), k->now);
    sqlite3_str_appendchar(k->out, 1, '}');
    return 0;
}

static int rpc_key_provider(void *ctx, const char *provider) {
    rpc_keys *k = ctx;
    pic_model m;
    char err[256], name[128];
    (void)snprintf(name, sizeof name, "%s/x", provider);
    if ((k->only && strcmp(k->only, provider) != 0) || pic_model_resolve(name, &m, err, sizeof err) != 0) {
        return 0;
    }
    return pic_cred_entries(provider, m.key_env, m.key_literal, rpc_key_entry, k) != 0;
}

typedef struct {
    sqlite3_str *out;
    const char *only;
    int n;
} rpc_ep_status;

static int rpc_ep_status_row(void *ctx, const pic_endpoint *e) {
    rpc_ep_status *s = ctx;
    pic_key_health eh;
    if (s->only && strcmp(s->only, e->name) != 0) {
        return 0;
    }
    (void)pic_cred_health_of(e->name, &eh);
    sqlite3_str_appendall(s->out, s->n++ ? ",{\"name\":" : "{\"name\":");
    rpc_keys_str(s->out, e->name);
    sqlite3_str_appendall(s->out, ",\"url\":");
    rpc_keys_str(s->out, e->url);
    sqlite3_str_appendall(s->out, ",\"api\":");
    rpc_keys_str(s->out, e->api ? e->api : PIC_ENDPOINT_API_DEFAULT);
    sqlite3_str_appendf(s->out, ",\"hasKey\":%s,\"hasMgmtKey\":%s,\"mgmtKind\":",
                        pic_cred_stored(e->name) ? "true" : "false", pic_endpoint_mgmt_stored(e->name) ? "true" : "false");
    if (e->mgmt_kind && *e->mgmt_kind) {
        rpc_keys_str(s->out, e->mgmt_kind);
    } else {
        sqlite3_str_appendall(s->out, "null");
    }
    sqlite3_str_appendall(s->out, ",\"statusAt\":");
    if (e->status_ms) {
        sqlite3_str_appendf(s->out, "%lld", e->status_ms);
    } else {
        sqlite3_str_appendall(s->out, "null");
    }
    sqlite3_str_appendall(s->out, ",\"status\":");
    if (e->status_json && *e->status_json) {
        sqlite3_str_appendall(s->out, e->status_json);
    } else {
        sqlite3_str_appendall(s->out, "null");
    }
    if (eh.has_windows) {
        pic_quota_window wins[PIC_QUOTA_MAX_WINDOWS];
        char clean[PIC_CRED_WINDOWS_CAP];
        int nw = pic_cred_windows_decode(eh.windows_json, wins, PIC_QUOTA_MAX_WINDOWS);
        if (nw > 0 && pic_keyhealth_encode_windows(wins, nw, clean, sizeof clean) > 0) {
            sqlite3_str_appendf(s->out, ",\"windows\":%s", clean);
        }
    }
    sqlite3_str_appendchar(s->out, 1, '}');
    return 0;
}

/* get_credentials's data for ONLY (NULL: every provider), led by "checked":CHECKED when it is not
 * negative; malloc'd, NULL out of memory. Never a value. */
static char *credentials_json(const char *only, int checked) {
    rpc_keys k = {sqlite3_str_new(NULL), only, 0, (long long)(pic_platform_get()->wall_ns() / 1000000), NULL, 0};
    char *json, *out;
    k.nspend = pic_cred_spend_all(k.now, &k.spend);
    if (k.nspend < 0) {
        k.nspend = 0;
    }
    sqlite3_str_appendall(k.out, "{");
    if (checked >= 0) {
        sqlite3_str_appendf(k.out, "\"checked\":%d,", checked);
    }
    sqlite3_str_appendall(k.out, "\"credentials\":[");
    (void)pic_providers_each(rpc_key_provider, &k);
    free(k.spend);
    k.spend = NULL;
    k.nspend = 0;
    sqlite3_str_appendall(k.out, "],\"bindings\":[");
    { /* the rules, by pattern: a model family to a provider's key */
        pic_cred_rule *rules = NULL;
        int n = pic_cred_rules(&rules), shown = 0;
        for (int i = 0; i < n; i++) {
            size_t pn = strcspn(rules[i].pattern, "/");
            char provider[PIC_CRED_PROVIDER_CAP];
            (void)snprintf(provider, sizeof provider, "%.*s", (int)pn, rules[i].pattern);
            if (only && strcmp(only, provider) != 0) {
                continue;
            }
            sqlite3_str_appendall(k.out, shown++ ? ",{\"pattern\":" : "{\"pattern\":");
            rpc_keys_str(k.out, rules[i].pattern);
            sqlite3_str_appendall(k.out, ",\"provider\":");
            rpc_keys_str(k.out, provider);
            sqlite3_str_appendall(k.out, ",\"label\":");
            rpc_keys_str(k.out, rules[i].label);
            sqlite3_str_appendchar(k.out, 1, '}');
        }
        free(rules);
    }
    sqlite3_str_appendall(k.out, "],\"endpoints\":[");
    {
        rpc_ep_status eps = {k.out, only, 0};
        (void)pic_endpoints_each(rpc_ep_status_row, &eps);
    }
    sqlite3_str_appendall(k.out, "]}");
    json = sqlite3_str_finish(k.out);
    out = json ? pic_strdup(json) : NULL;
    sqlite3_free(json);
    return out;
}

/* The free checks of ONLY's keys (NULL: every provider's), opening the store as a request would
 * (RPC never asks on a terminal: a locked store is opened with unlock first): how many were
 * checked, or -1. */
static int run_checks(const char *only, int active_only) {
    pic_keyprobe_opts probe;
    memset(&probe, 0, sizeof probe);
    probe.force = 1;
    probe.active_only = active_only;
    probe.provider = only;
    return pic_keyprobe(&probe);
}

/* get_credentials [provider]: every key of every provider (or one), with what pic knows of it; never a value. */
static int rpc_get_credentials(pic_rpc_call *c) {
    sqlite3 *udb = pic_userdb(c->err, sizeof c->err);
    char *only = udb ? pic_json_body(udb, "SELECT json_extract(?1, '$.provider')", 1, c->line) : NULL;
    if (!udb) {
        return -1;
    }
    c->data = credentials_json(only, -1);
    free(only);
    return 0;
}

/* check_credentials [provider] [active]: the free checks now (nothing sent but each key to its own
 * provider's check), then get_credentials's answer with "checked". */
static int rpc_check_credentials(pic_rpc_call *c) {
    sqlite3 *udb = pic_userdb(c->err, sizeof c->err);
    char *only = udb ? pic_json_body(udb, "SELECT json_extract(?1, '$.provider')", 1, c->line) : NULL;
    char *act = udb ? pic_json_body(udb, "SELECT json_extract(?1, '$.active')", 1, c->line) : NULL;
    int n;
    if (!udb) {
        return -1;
    }
    n = run_checks(only, act && strcmp(act, "1") == 0);
    free(act);
    if (n < 0) {
        free(only);
        (void)snprintf(c->err, sizeof c->err, "cannot read ~/.pic/pic.sqlite");
        return -1;
    }
    c->data = credentials_json(only, n);
    free(only);
    return 0;
}

typedef struct {
    const char *label;
    char name[PIC_CRED_NAME_CAP];
} entry_find;

static int entry_named(void *ctx, const pic_cred_entry *e) {
    entry_find *f = ctx;
    if (strcmp(e->label, f->label) == 0) {
        (void)snprintf(f->name, sizeof f->name, "%s", e->name);
        return 1;
    }
    return 0;
}

/* The name PROVIDER's key LABEL is kept under (its health and expiry), into out: 0, or -1 when it has none. */
static int key_name(const pic_model *m, const char *label, char *out, size_t cap) {
    entry_find f = {label && *label ? label : "default", ""};
    (void)pic_cred_entries(m->provider, m->key_env, m->key_literal, entry_named, &f);
    (void)snprintf(out, cap, "%s", f.name);
    return f.name[0] ? 0 : -1;
}

/* Records WHEN (pic_cred_expiry_parse's forms) as the expiry of PROVIDER's key LABEL. 0, or -1 with err. */
static int record_expiry(const pic_model *m, const char *label, const char *when, long long *ms, char *err, size_t errcap) {
    char name[PIC_CRED_NAME_CAP];
    long long now = (long long)(pic_platform_get()->wall_ns() / 1000000);
    if (pic_cred_expiry_parse(when, now, ms) != 0) {
        (void)snprintf(err, errcap, "an expiry is a date (2027-01-31), a time (RFC 3339), a number of days (30d) or never");
        return -1;
    }
    if (key_name(m, label, name, sizeof name) != 0) {
        (void)snprintf(err, errcap, "%s has no key named \"%.40s\": pic auth status lists its keys", m->provider,
                       label && *label ? label : "default");
        return -1;
    }
    if (pic_cred_expiry_set(name, *ms, "recorded") != 0) {
        (void)snprintf(err, errcap, "cannot save the expiry in ~/.pic/pic.sqlite");
        return -1;
    }
    return 0;
}

/* Records SPEC (amount, or none/0 to clear) with optional PERIOD_OPT ("monthly"|"total")
 * as the local budget cap of PROVIDER's key LABEL. 0, or -1 with err. */
static int record_budget(const pic_model *m, const char *label, const char *spec, const char *period_opt, double *amount,
                         char *period, size_t period_cap, char *err, size_t errcap) {
    char name[PIC_CRED_NAME_CAP];
    if (pic_cred_budget_parse(spec, amount, period, period_cap) != 0) {
        (void)snprintf(err, errcap, "a budget is a dollar amount (50, 50/mo, 100 total) or none");
        return -1;
    }
    if (period_opt && *period_opt) {
        if (strcmp(period_opt, "monthly") != 0 && strcmp(period_opt, "total") != 0) {
            (void)snprintf(err, errcap, "budget --period must be monthly or total");
            return -1;
        }
        (void)snprintf(period, period_cap, "%s", period_opt);
    }
    if (key_name(m, label, name, sizeof name) != 0) {
        (void)snprintf(err, errcap, "%s has no key named \"%.40s\": pic auth status lists its keys", m->provider,
                       label && *label ? label : "default");
        return -1;
    }
    if (pic_cred_budget_set(name, *amount, period) != 0) {
        (void)snprintf(err, errcap, "cannot save the budget cap in ~/.pic/pic.sqlite");
        return -1;
    }
    return 0;
}

/* PROVIDER as a provider pic knows, into m: 0, or -1 with err. */
static int auth_provider(const char *provider, pic_model *m, char *err, size_t errcap) {
    char name[128];
    (void)snprintf(name, sizeof name, "%s/x", provider ? provider : "");
    if (!provider || !*provider || strchr(provider, ':') || pic_model_resolve(name, m, err, errcap) != 0 ||
        strcmp(m->provider, provider) != 0) {
        (void)snprintf(err, errcap, "unknown provider %.64s (pic models --all lists them)", provider ? provider : "");
        return -1;
    }
    return 0;
}

/* auth_provider, and also a name that only holds a key (web_search's): for storing one. */
static int auth_key_provider(const char *provider, pic_model *m, char *err, size_t errcap) {
    return provider && pic_model_keyname(provider, m) ? 0 : auth_provider(provider, m, err, errcap);
}

/* The label PROVIDER's requests use now, into out ("" when none). */
static void active_label(const pic_model *m, char *out, size_t cap) {
    pic_cred_used u;
    (void)snprintf(out, cap, "%s", pic_cred_active(m->provider, m->key_env, m->key_literal, &u) == 0 ? u.label : "");
}

/* Stores KEY as PROVIDER's key LABEL (NULL: its own), unless that key is already there (*changed 0);
 * USE also makes it the provider's saved choice. *active: whether requests use it now. 0, or -1
 * with err. The key is never written anywhere else. */
static int add_key(const char *provider, const char *label, const char *key, int use, int *changed, int *in_use, char *err,
                   size_t errcap) {
    pic_model m;
    char now[PIC_CRED_LABEL_CAP];
    const char *l = label && *label ? label : "default";
    int same;
    *changed = *in_use = 0;
    if (auth_key_provider(provider, &m, err, errcap) != 0) {
        return -1;
    }
    if (strcmp(l, "default") != 0 && pic_cred_label_check(l, err, errcap) != 0) {
        return -1;
    }
    if (!key || !*key) {
        (void)snprintf(err, errcap, "no key given");
        return -1;
    }
    if ((same = pic_cred_same(provider, l, key, err, errcap)) < 0) {
        return -1;
    }
    if (!same) {
        if (pic_cred_login_as(provider, l, key, err, errcap) != 0) {
            return -1;
        }
        *changed = 1;
    }
    if (use) {
        active_label(&m, now, sizeof now);
        if (strcmp(now, l) != 0) {
            if (pic_cred_use(provider, l, m.key_env, m.key_literal, err, errcap) != 0) {
                return -1;
            }
            *changed = 1;
        }
    }
    active_label(&m, now, sizeof now);
    *in_use = strcmp(now, l) == 0;
    return 0;
}

static char *added_json(const char *provider, const char *label, int changed, int in_use) {
    sqlite3_str *o = sqlite3_str_new(NULL);
    char *json, *out;
    sqlite3_str_appendall(o, "{\"provider\":");
    rpc_keys_str(o, provider);
    sqlite3_str_appendall(o, ",\"label\":");
    rpc_keys_str(o, label && *label ? label : "default");
    sqlite3_str_appendf(o, ",\"kind\":\"api_key\",\"changed\":%s,\"active\":%s}", changed ? "true" : "false",
                        in_use ? "true" : "false");
    json = sqlite3_str_finish(o);
    out = json ? pic_strdup(json) : NULL;
    sqlite3_free(json);
    return out;
}

static void json_text(FILE *out, const char *v) {
    sqlite3_str *o = sqlite3_str_new(NULL);
    char *json;
    rpc_keys_str(o, v);
    json = sqlite3_str_finish(o);
    fputs(json ? json : "\"\"", out);
    sqlite3_free(json);
}

/* pic models use MODEL [--key LABEL] [--json]: MODEL is the model new conversations start on, and
 * with --key its provider's saved key is LABEL; a key it does not have changes nothing (exit 1).
 * Again changes nothing and says so. */
static int models_use(int argc, char **argv) {
    const char *model = NULL, *label = NULL;
    int json = 0, changed = 0;
    pic_model m;
    char err[PIC_ERR_CAP], name[200], before[PIC_CRED_LABEL_CAP] = "", *def;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) {
            json = 1;
        } else if (strcmp(argv[i], "--key") == 0 && i + 1 < argc) {
            label = argv[++i];
        } else if (argv[i][0] != '-' && !model) {
            model = argv[i];
        } else {
            return usage();
        }
    }
    if (!model) {
        return usage();
    }
    if (pic_model_resolve(model, &m, err, sizeof err) != 0) {
        fprintf(stderr, "pic: %s\n", err);
        return 1;
    }
    (void)snprintf(name, sizeof name, "%s/%s", m.provider, m.id);
    if (label && !pic_cred_has(m.provider, label, m.key_env, m.key_literal)) {
        fprintf(stderr, "pic: no key \"%s\" for %s (pic auth status lists its keys)\n", label, m.provider);
        return 1;
    }
    def = setting("defaultModel");
    changed = !def || strcmp(def, name) != 0;
    free(def);
    if (changed && (set_setting("defaultModel", name) != 0 || set_setting("lastModel", NULL) != 0)) {
        fputs("pic: cannot save the setting in ~/.pic/pic.sqlite\n", stderr);
        return 1;
    }
    if (label) {
        active_label(&m, before, sizeof before);
        if (pic_cred_use(m.provider, label, m.key_env, m.key_literal, err, sizeof err) != 0) {
            fprintf(stderr, "pic: %s\n", err);
            return 1;
        }
        changed |= strcmp(before, label) != 0;
    }
    if (json) {
        fputs("{\"model\":", stdout);
        json_text(stdout, name);
        if (label) {
            char cred[PIC_CRED_NAME_CAP];
            (void)snprintf(cred, sizeof cred, "%s:%s", m.provider, label);
            fputs(",\"credential\":", stdout);
            json_text(stdout, cred);
        }
        printf(",\"changed\":%s}\n", changed ? "true" : "false");
    } else {
        printf(label ? "default model: %s, key \"%s\"\n" : "default model: %s\n", name, label);
    }
    return 0;
}

/* add_credential provider [label] key [use]: stores an API key, sealed; the same key again changes
 * nothing. data: provider, label, kind, changed, active. Never echoes the key. */
static int rpc_add_credential(pic_rpc_call *c) {
    sqlite3 *udb = pic_userdb(c->err, sizeof c->err);
    char *provider = udb ? pic_json_body(udb, "SELECT json_extract(?1, '$.provider')", 1, c->line) : NULL;
    char *label = udb ? pic_json_body(udb, "SELECT json_extract(?1, '$.label')", 1, c->line) : NULL;
    char *key = udb ? pic_json_body(udb, "SELECT json_extract(?1, '$.key')", 1, c->line) : NULL;
    char *use = udb ? pic_json_body(udb, "SELECT json_extract(?1, '$.use')", 1, c->line) : NULL;
    int changed = 0, in_use = 0, rc = -1;
    char *when = udb ? pic_json_body(udb, "SELECT json_extract(?1, '$.expires_at')", 1, c->line) : NULL;
    if (udb && add_key(provider, label, key, use && strcmp(use, "1") == 0, &changed, &in_use, c->err, sizeof c->err) == 0) {
        pic_model m;
        long long ms;
        if (!when || (auth_provider(provider, &m, c->err, sizeof c->err) == 0 &&
                      record_expiry(&m, label, when, &ms, c->err, sizeof c->err) == 0)) {
            c->data = added_json(provider, label, changed, in_use);
            rc = 0;
        }
    }
    free(when);
    if (key) {
        pic_cred_wipe(key, strlen(key));
    }
    free(provider);
    free(label);
    free(key);
    free(use);
    return rc;
}

/* set_credential provider label [persist]: this RPC process's requests to provider use its key
 * label from the next one; with persist also the saved choice (pic auth use). data: provider,
 * label, persist, changed. */
static int rpc_set_credential(pic_rpc_call *c) {
    sqlite3 *udb = pic_userdb(c->err, sizeof c->err);
    char *provider = udb ? pic_json_body(udb, "SELECT json_extract(?1, '$.provider')", 1, c->line) : NULL;
    char *label = udb ? pic_json_body(udb, "SELECT json_extract(?1, '$.label')", 1, c->line) : NULL;
    char *persist = udb ? pic_json_body(udb, "SELECT json_extract(?1, '$.persist')", 1, c->line) : NULL;
    int save = persist && strcmp(persist, "1") == 0, changed = 0;
    pic_model m;
    char before[PIC_CRED_LABEL_CAP], *saved = NULL, key[PIC_CRED_PROVIDER_CAP + 16];
    int rc = -1;
    c->data = NULL;
    if (!provider || !label) {
        (void)snprintf(c->err, sizeof c->err, "set_credential needs provider and label");
    } else if (auth_provider(provider, &m, c->err, sizeof c->err) != 0) {
        /* said */
    } else if (!pic_cred_has(provider, label, m.key_env, m.key_literal)) {
        (void)snprintf(c->err, sizeof c->err, "%s has no key named \"%.40s\": pic auth status lists its keys", provider, label);
    } else {
        (void)snprintf(key, sizeof key, "activeKey:%s", provider);
        saved = pic_setting(key);
        active_label(&m, before, sizeof before);
        if (save && pic_cred_use(provider, label, m.key_env, m.key_literal, c->err, sizeof c->err) != 0) {
            /* said */
        } else if (pic_cred_override(provider, label) != 0) { /* this process's requests */
            (void)snprintf(c->err, sizeof c->err, "too many providers with a chosen key in this process");
        } else {
            sqlite3_str *o = sqlite3_str_new(NULL);
            char *json;
            changed = strcmp(before, label) != 0 || (save && !(saved && strcmp(saved, label) == 0));
            sqlite3_str_appendall(o, "{\"provider\":");
            rpc_keys_str(o, provider);
            sqlite3_str_appendall(o, ",\"label\":");
            rpc_keys_str(o, label);
            sqlite3_str_appendf(o, ",\"persist\":%s,\"changed\":%s}", save ? "true" : "false", changed ? "true" : "false");
            json = sqlite3_str_finish(o);
            c->data = json ? pic_strdup(json) : NULL;
            sqlite3_free(json);
            rc = 0;
        }
    }
    free(saved);
    free(provider);
    free(label);
    free(persist);
    return rc;
}

static const pic_rpc_command main_get_credentials = {"get_credentials", "every provider's keys with what pic knows of each",
                                                     PIC_RPC_JOURNAL_FREE | PIC_RPC_IMMEDIATE, rpc_get_credentials};
static const pic_rpc_command main_set_credential = {"set_credential", "the key this process's requests to a provider use",
                                                    PIC_RPC_JOURNAL_FREE | PIC_RPC_IMMEDIATE, rpc_set_credential};
/* set_model_credential pattern label: the models PATTERN matches use that key of their provider (label
 * null: no rule). Saved. data: pattern, provider, label, changed. */
static int rpc_set_model_credential(pic_rpc_call *c) {
    sqlite3 *udb = pic_userdb(c->err, sizeof c->err);
    char *pattern = udb ? pic_json_body(udb, "SELECT json_extract(?1, '$.pattern')", 1, c->line) : NULL;
    char *label = udb ? pic_json_body(udb, "SELECT json_extract(?1, '$.label')", 1, c->line) : NULL;
    char provider[PIC_CRED_PROVIDER_CAP];
    pic_model m;
    int rc = -1, changed;
    (void)snprintf(provider, sizeof provider, "%.*s", pattern ? (int)strcspn(pattern, "/") : 0, pattern ? pattern : "");
    if (!pattern || !strchr(pattern, '/')) {
        (void)snprintf(c->err, sizeof c->err, "set_model_credential needs pattern (provider/model, '*' for any part)");
    } else if (auth_provider(provider, &m, c->err, sizeof c->err) != 0) {
        /* said */
    } else if ((changed = pic_cred_rule_set(provider, pattern, label, m.key_env, m.key_literal, c->err, sizeof c->err)) >= 0) {
        sqlite3_str *o = sqlite3_str_new(NULL);
        char *json;
        sqlite3_str_appendall(o, "{\"pattern\":");
        rpc_keys_str(o, pattern);
        sqlite3_str_appendall(o, ",\"provider\":");
        rpc_keys_str(o, provider);
        sqlite3_str_appendall(o, ",\"label\":");
        if (label) {
            rpc_keys_str(o, label);
        } else {
            sqlite3_str_appendall(o, "null");
        }
        sqlite3_str_appendf(o, ",\"changed\":%s}", changed ? "true" : "false");
        json = sqlite3_str_finish(o);
        c->data = json ? pic_strdup(json) : NULL;
        sqlite3_free(json);
        rc = 0;
    }
    free(pattern);
    free(label);
    return rc;
}

/* set_credential_expiry provider [label] expires_at: records when that key expires (a date, an RFC 3339
 * time, Nd, or null for none). data: provider, label, expires_at, expiry_source. */
static int rpc_set_credential_expiry(pic_rpc_call *c) {
    sqlite3 *udb = pic_userdb(c->err, sizeof c->err);
    char *provider = udb ? pic_json_body(udb, "SELECT json_extract(?1, '$.provider')", 1, c->line) : NULL;
    char *label = udb ? pic_json_body(udb, "SELECT json_extract(?1, '$.label')", 1, c->line) : NULL;
    char *when = udb ? pic_json_body(udb, "SELECT coalesce(json_extract(?1, '$.expires_at'), 'never')", 1, c->line) : NULL;
    pic_model m;
    long long ms = 0;
    int rc = -1;
    if (udb && auth_provider(provider, &m, c->err, sizeof c->err) == 0 &&
        record_expiry(&m, label, when ? when : "never", &ms, c->err, sizeof c->err) == 0) {
        sqlite3_str *o = sqlite3_str_new(NULL);
        char iso[40], *json;
        sqlite3_str_appendall(o, "{\"provider\":");
        rpc_keys_str(o, provider);
        sqlite3_str_appendall(o, ",\"label\":");
        rpc_keys_str(o, label && *label ? label : "default");
        if (ms) {
            iso_ms(ms, iso, sizeof iso);
            sqlite3_str_appendf(o, ",\"expires_at\":\"%s\",\"expiry_source\":\"recorded\"}", iso);
        } else {
            sqlite3_str_appendall(o, ",\"expires_at\":null}");
        }
        json = sqlite3_str_finish(o);
        c->data = json ? pic_strdup(json) : NULL;
        sqlite3_free(json);
        rc = 0;
    }
    free(provider);
    free(label);
    free(when);
    return rc;
}

/* set_credential_budget provider [label] amount [period]: records a local dollar cap for that key
 * (amount null or 0 clears it; period monthly or total, default monthly). */
static int rpc_set_credential_budget(pic_rpc_call *c) {
    sqlite3 *udb = pic_userdb(c->err, sizeof c->err);
    char *provider = udb ? pic_json_body(udb, "SELECT json_extract(?1, '$.provider')", 1, c->line) : NULL;
    char *label = udb ? pic_json_body(udb, "SELECT json_extract(?1, '$.label')", 1, c->line) : NULL;
    char *amt_s = udb ? pic_json_body(udb, "SELECT coalesce(CAST(json_extract(?1, '$.amount') AS TEXT), 'none')", 1, c->line) : NULL;
    char *per_opt = udb ? pic_json_body(udb, "SELECT json_extract(?1, '$.period')", 1, c->line) : NULL;
    pic_model m;
    double amount = 0.0;
    char period[16] = "monthly";
    int rc = -1;
    if (udb && auth_provider(provider, &m, c->err, sizeof c->err) == 0 &&
        record_budget(&m, label, amt_s ? amt_s : "none", per_opt, &amount, period, sizeof period, c->err, sizeof c->err) == 0) {
        sqlite3_str *o = sqlite3_str_new(NULL);
        char *json;
        sqlite3_str_appendall(o, "{\"provider\":");
        rpc_keys_str(o, provider);
        sqlite3_str_appendall(o, ",\"label\":");
        rpc_keys_str(o, label && *label ? label : "default");
        if (amount > 0.0) {
            sqlite3_str_appendf(o, ",\"amount\":%.2f,\"period\":\"%s\"}", amount, period);
        } else {
            sqlite3_str_appendall(o, ",\"amount\":null}");
        }
        json = sqlite3_str_finish(o);
        c->data = json ? pic_strdup(json) : NULL;
        sqlite3_free(json);
        rc = 0;
    }
    free(provider);
    free(label);
    free(amt_s);
    free(per_opt);
    return rc;
}

static int profile_json(void *ctx, const char *name, const char *model, const char *key, const char *thinking) {
    sqlite3_str *o = ctx;
    const char *slash = strchr(model, '/');
    char cred[PIC_CRED_NAME_CAP] = "";
    if (*key && slash) {
        (void)snprintf(cred, sizeof cred, "%.*s:%s", (int)(slash - model), model, key);
    }
    sqlite3_str_appendall(o, sqlite3_str_length(o) > 13 ? ",{\"name\":" : "{\"name\":");
    rpc_keys_str(o, name);
    sqlite3_str_appendall(o, ",\"model\":");
    rpc_keys_str(o, model);
    sqlite3_str_appendall(o, ",\"credential\":");
    if (cred[0]) {
        rpc_keys_str(o, cred);
    } else {
        sqlite3_str_appendall(o, "null");
    }
    sqlite3_str_appendall(o, ",\"thinking\":");
    if (*thinking) {
        rpc_keys_str(o, thinking);
    } else {
        sqlite3_str_appendall(o, "null");
    }
    sqlite3_str_appendchar(o, 1, '}');
    return 0;
}

/* get_profiles: each profile's name, model, credential (provider:label or null) and thinking. */
static int rpc_get_profiles(pic_rpc_call *c) {
    sqlite3_str *o = sqlite3_str_new(NULL);
    char *json;
    sqlite3_str_appendall(o, "{\"profiles\":[");
    if (pic_profiles_each(profile_json, o) != 0) {
        sqlite3_free(sqlite3_str_finish(o));
        (void)snprintf(c->err, sizeof c->err, "cannot read ~/.pic/pic.sqlite");
        return -1;
    }
    sqlite3_str_appendall(o, "]}");
    json = sqlite3_str_finish(o);
    c->data = json ? pic_strdup(json) : NULL;
    sqlite3_free(json);
    return 0;
}

static const pic_rpc_command main_get_profiles = {"get_profiles", "the profiles: a name for a model, a key and a thinking level",
                                                  PIC_RPC_JOURNAL_FREE | PIC_RPC_IMMEDIATE, rpc_get_profiles};
static const pic_rpc_command main_set_credential_expiry = {"set_credential_expiry", "record when a key expires",
                                                           PIC_RPC_JOURNAL_FREE | PIC_RPC_IMMEDIATE, rpc_set_credential_expiry};
static const pic_rpc_command main_set_credential_budget = {"set_credential_budget", "record a local spend cap for a key",
                                                           PIC_RPC_JOURNAL_FREE | PIC_RPC_IMMEDIATE, rpc_set_credential_budget};
static const pic_rpc_command main_set_model_credential = {"set_model_credential", "the key a family of models uses: a saved rule",
                                                          PIC_RPC_JOURNAL_FREE | PIC_RPC_IMMEDIATE, rpc_set_model_credential};
static const pic_rpc_command main_add_credential = {"add_credential", "store an API key, sealed; the same key again changes nothing",
                                                    PIC_RPC_JOURNAL_FREE | PIC_RPC_IMMEDIATE, rpc_add_credential};
static const pic_rpc_command main_check_credentials = {"check_credentials", "run the free checks, then every key with what is left",
                                                       PIC_RPC_JOURNAL_FREE, rpc_check_credentials};

/* The RPC command registry: the commands components answer. */
static const pic_rpc_command *const rpc_commands[] = {
    &pic_rewind_rpc,      &pic_models_rpc,      &pic_commands_rpc,    &main_get_credentials, &main_set_credential, &main_add_credential, &main_check_credentials, &main_set_model_credential, &main_set_credential_expiry, &main_set_credential_budget, &main_get_profiles,
    &pic_providers_rpc,   &pic_context_rpc,     &pic_files_rpc,       &pic_help_rpc,         &pic_changelog_rpc,
    &pic_compaction_settings_rpc, &pic_get_setting_rpc, &pic_set_setting_rpc, &pic_get_settings_rpc, &pic_get_trust_rpc, &pic_set_trust_rpc,
    &pic_get_scoped_rpc,  &pic_set_scoped_rpc,  &pic_get_recent_rpc,  &pic_report_bug_rpc,  &pic_get_phones_rpc,   &pic_get_hooks_rpc,
    &pic_proc_start_rpc,  &pic_proc_end_rpc,    &pic_get_endpoints_rpc, &pic_add_endpoint_rpc, &pic_remove_endpoint_rpc,
    &pic_refresh_endpoints_rpc, &pic_get_mcp_servers_rpc, &pic_add_mcp_server_rpc,
    &pic_remove_mcp_server_rpc, &pic_refresh_mcp_servers_rpc, &pic_set_mcp_server_enabled_rpc,
    &pic_set_mcp_tool_exposure_rpc, &pic_logout_mcp_server_rpc,
    &pic_get_harnesses_rpc, &pic_add_harness_rpc, &pic_remove_harness_rpc, &pic_test_harness_rpc,
    &pic_spawn_subagent_rpc, &pic_resume_subagent_rpc, &pic_get_subagents_rpc, &pic_inspect_subagent_rpc,
    &pic_steer_subagent_rpc,
    &pic_stop_subagent_rpc, &pic_decide_subagent_permission_rpc, &pic_configure_subagent_rpc,
    &pic_get_wakes_rpc, &pic_create_wake_rpc, &pic_pause_wake_rpc, &pic_resume_wake_rpc,
    &pic_stop_wake_rpc, &pic_pause_wakes_rpc, &pic_approve_wake_rpc, &pic_decline_wake_rpc, &pic_set_codemode_rpc,
    &pic_get_asks_rpc, &pic_answer_ask_rpc, &pic_get_permission_mode_rpc, &pic_set_permission_mode_rpc};

/* The terminal interface's commands: answered here, in this process, by the registry. */
static pic_rpc_host tui_host;

static char *tui_ask(const char *session, const char *model, const char *line) {
    return pic_rpc_answer(&tui_host, session, model, line);
}

/* pic remote's: a component's journal-free command, for a phone (no journal is opened). */
static void remote_initial_model(char *out, size_t cap) {
    char why[200];
    out[0] = '\0';
    initial_model(out, cap, why, sizeof why);
}

static char *remote_ask(const char *workspace, const char *model, const char *line) {
    pic_rpc_host h;
    memset(&h, 0, sizeof h);
    h.workspace = workspace;
    h.commands = rpc_commands;
    h.ncommands = sizeof rpc_commands / sizeof rpc_commands[0];
    return pic_rpc_answer(&h, "", model, line);
}

#ifdef PIC_FAULTS
/* PIC_TEST_TOOL=NAME:safe|unsafe:LEDGER (dev builds only): a component's tool, on by default,
 * that appends its input to LEDGER and answers "NAME ran: INPUT" (test/pic/registry.sh). */
static char main_test_name[64], main_test_schema[256], main_test_ledger[4096];
static pic_tool_def main_test_tool;

static int main_test_on(void) { return 1; }

static char *main_test_run(void *state, const char *workspace, const char *tool, const pic_tool_args *args,
                           const pic_tool_hooks *h, int *is_error) {
    const char *input = h->input ? h->input : "null";
    size_t n = strlen(tool) + strlen(input) + 8;
    char *out;
    FILE *f;
    (void)state;
    (void)workspace;
    (void)args;
    *is_error = 0;
    if (h->started == NULL || h->started(h->ctx, NULL, 0) != 0) {
        return NULL;
    }
    if (!(out = malloc(n))) {
        return NULL;
    }
    if (!(f = fopen(main_test_ledger, "a")) || fprintf(f, "%s\n", input) < 0 || fclose(f) != 0) {
        *is_error = 1;
        (void)snprintf(out, n, "%s failed", tool);
        return out;
    }
    (void)snprintf(out, n, "%s ran: %s", tool, input);
    return out;
}

/* PIC_TEST_NESTED (dev builds only): a tool "nest", replay-unsafe and on by default, that calls
 * tools: its input {"rounds": [[{"tool", "input"}, ...], ...]} is run round by round through
 * hooks->call, and it answers one line per inner call, "ROUND.I TOOL ok|error: RESULT"
 * (test/pic/nested.sh). */
static pic_tool_def main_nest_tool;

static char *main_nest_run(void *state, const char *workspace, const char *tool, const pic_tool_args *args,
                           const pic_tool_hooks *h, int *is_error) {
    sqlite3 *db = NULL;
    sqlite3_stmt *q = NULL;
    char *out = NULL;
    size_t len = 0, cap = 0;
    int rounds = 0, lost = 0;
    (void)state;
    (void)workspace;
    (void)tool;
    (void)args;
    *is_error = 0;
    if (h->started == NULL || h->started(h->ctx, NULL, 0) != 0) {
        return NULL;
    }
    if (!h->call) {
        *is_error = 1;
        return strdup("nest cannot call tools here");
    }
    if (sqlite3_open(":memory:", &db) != SQLITE_OK ||
        sqlite3_prepare_v2(db, "SELECT coalesce(json_array_length(?1, '$.rounds'), 0)", -1, &q, NULL) != SQLITE_OK) {
        sqlite3_close(db);
        return NULL;
    }
    sqlite3_bind_text(q, 1, h->input ? h->input : "{}", -1, SQLITE_STATIC);
    rounds = sqlite3_step(q) == SQLITE_ROW ? sqlite3_column_int(q, 0) : 0;
    sqlite3_finalize(q);
    for (int r = 0; r < rounds && !lost; r++) {
        pic_nested_call calls[16];
        size_t n = 0;
        memset(calls, 0, sizeof calls);
        if (sqlite3_prepare_v2(db,
                               "SELECT json_extract(value, '$.tool'), json(json_extract(value, '$.input'))"
                               " FROM json_each(?1, '$.rounds[' || ?2 || ']') ORDER BY key",
                               -1, &q, NULL) != SQLITE_OK) {
            break;
        }
        sqlite3_bind_text(q, 1, h->input, -1, SQLITE_STATIC);
        sqlite3_bind_int(q, 2, r);
        while (n < 16 && sqlite3_step(q) == SQLITE_ROW) {
            const char *t = (const char *)sqlite3_column_text(q, 0), *in = (const char *)sqlite3_column_text(q, 1);
            calls[n].tool = strdup(t ? t : "");
            calls[n].input = strdup(in ? in : "{}");
            n++;
        }
        sqlite3_finalize(q);
        if (h->call(h->call_ctx, calls, n) != 0) {
            lost = 1;
        }
        for (size_t i = 0; i < n; i++) {
            if (!lost) {
                size_t need = strlen(calls[i].tool) + strlen(calls[i].result) + 48;
                if (len + need >= cap) {
                    char *grown = realloc(out, cap = (len + need) * 2);
                    if (!grown) {
                        lost = 1;
                    } else {
                        out = grown;
                    }
                }
                if (!lost) {
                    len += (size_t)snprintf(out + len, cap - len, "%d.%zu %s %s: %s\n", r + 1, i + 1, calls[i].tool,
                                            calls[i].is_error ? "error" : "ok", calls[i].result);
                }
            }
            free((char *)(uintptr_t)calls[i].tool);
            free((char *)(uintptr_t)calls[i].input);
            free(calls[i].result);
            free(calls[i].image);
        }
    }
    sqlite3_close(db);
    if (lost) {
        free(out);
        return NULL;
    }
    return out ? out : strdup("no calls");
}

/* PIC_TEST_ASK (dev builds only): a tool "ask_person", replay-safe, that puts its input {"kind",
 * "title", "body", "options", "placeholder"} to the person as an ask keyed by its call (ask.h) and
 * waits for it: "answered: VALUE", or how it closed (test/pic/ask.sh). A replay after a crash finds
 * the same ask, answered or still open. */
static pic_tool_def main_ask_tool;

static char *main_ask_run(void *state, const char *workspace, const char *tool, const pic_tool_args *args,
                          const pic_tool_hooks *h, int *is_error) {
    pic_store s;
    sqlite3_stmt *q = NULL;
    char key[64], sid[64] = "", st[16] = "", *value = NULL, *out = NULL, id[PIC_ASK_ID_LEN + 1];
    char *f[5] = {NULL, NULL, NULL, NULL, NULL};
    long long sub = 0;
    int rc;
    (void)state;
    (void)workspace;
    (void)tool;
    (void)args;
    *is_error = 1;
    if (!h->journal || h->started == NULL || h->started(h->ctx, NULL, 0) != 0) {
        return NULL;
    }
    if (pic_open_narrow(&s, h->journal) != 0) {
        pic_close(&s);
        return strdup("ask_person cannot open the journal");
    }
    if (sqlite3_prepare_v2(s.db,
                           "SELECT u.session_id, json_extract(?2, '$.kind'), json_extract(?2, '$.title'), json_extract(?2, '$.body'),"
                           " json(json_extract(?2, '$.options')), json_extract(?2, '$.placeholder'), u.id FROM pic_effect f"
                           " JOIN pic_entry e ON e.seq = f.entry_seq JOIN pic_submission u ON u.id = e.submission_id WHERE f.id = ?1",
                           -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(q, 1, h->effect);
        sqlite3_bind_text(q, 2, h->input ? h->input : "{}", -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            (void)snprintf(sid, sizeof sid, "%s", (const char *)sqlite3_column_text(q, 0));
            for (int i = 0; i < 5; i++) {
                if (sqlite3_column_type(q, i + 1) != SQLITE_NULL) {
                    f[i] = strdup((const char *)sqlite3_column_text(q, i + 1));
                }
            }
            sub = sqlite3_column_int64(q, 6);
        }
    }
    sqlite3_finalize(q);
    (void)snprintf(key, sizeof key, "fx:%lld", h->effect);
    pic_ask_new a = {key, sid, sub, f[0], f[1], f[2], f[3], f[4], 0};
    if ((rc = pic_ask_open(&s, &a, id)) != 0) {
        out = strdup(s.err);
    } else if ((rc = pic_ask_wait(&s, id, st, sizeof st, &value)) == 1) {
        (void)pic_ask_withdraw(&s, key);
        out = strdup("interrupted: the question was withdrawn");
    } else if (rc == 0) {
        size_t n = strlen(st) + (value ? strlen(value) : 0) + 16;
        if ((out = malloc(n))) {
            (void)snprintf(out, n, "%s: %s", st, value ? value : "null");
        }
        *is_error = 0;
    } else {
        out = strdup(s.err);
    }
    for (int i = 0; i < 5; i++) {
        free(f[i]);
    }
    free(value);
    pic_close(&s);
    return out;
}

static void main_test_tool_register(void) {
    const char *spec = getenv("PIC_TEST_TOOL"), *c1, *c2;
    size_t len;
    if (getenv("PIC_TEST_NESTED")) {
        main_nest_tool = (pic_tool_def){"nest",
                                        "{\"name\":\"nest\",\"description\":\"Calls tools.\",\"input_schema\":"
                                        "{\"type\":\"object\",\"properties\":{}}}",
                                        0, 0, PIC_TIER_EXTERNAL, 0, main_test_on, main_nest_run, NULL, 0};
        (void)pic_tool_register(&main_nest_tool);
    }
    if (getenv("PIC_TEST_ASK")) {
        main_ask_tool = (pic_tool_def){"ask_person",
                                       "{\"name\":\"ask_person\",\"description\":\"Asks the person.\",\"input_schema\":"
                                       "{\"type\":\"object\",\"properties\":{}}}",
                                       1, 0, PIC_TIER_EXTERNAL, 0, main_test_on, main_ask_run, NULL, 0};
        (void)pic_tool_register(&main_ask_tool);
    }
    if (!spec || !(c1 = strchr(spec, ':')) || !(c2 = strchr(c1 + 1, ':')) || (len = (size_t)(c1 - spec)) == 0 ||
        len >= sizeof main_test_name || strspn(spec, "abcdefghijklmnopqrstuvwxyz_") < len) {
        return;
    }
    (void)snprintf(main_test_name, sizeof main_test_name, "%.*s", (int)len, spec);
    (void)snprintf(main_test_ledger, sizeof main_test_ledger, "%s", c2 + 1);
    (void)snprintf(main_test_schema, sizeof main_test_schema,
                   "{\"name\":\"%s\",\"description\":\"Records its input.\",\"input_schema\":{\"type\":\"object\","
                   "\"properties\":{}}}",
                   main_test_name);
    main_test_tool = (pic_tool_def){main_test_name, main_test_schema, strncmp(c1 + 1, "safe:", 5) == 0, 0,
                                    PIC_TIER_EXTERNAL, 0, main_test_on, main_test_run, NULL, 0};
    (void)pic_tool_register(&main_test_tool);
}
#endif

/* A provider name for --provider must be non-empty and contain no '/' or whitespace. */
static int valid_provider_name(const char *s) {
    if (!s || !*s) {
        return 0;
    }
    for (; *s; s++) {
        if (*s == '/' || isspace((unsigned char)*s)) {
            return 0;
        }
    }
    return 1;
}

static int do_fork_opt(const char *db, const char *from, const char *name, char *out, size_t cap) {
    pic_store fs;
    if (open_store(&fs, db) != 0 || pic_fork(&fs, from, 0, out, cap) != 0 ||
        (name && pic_session_name(&fs, out, name) != 0)) {
        fprintf(stderr, "pic: %s\n", fs.err);
        pic_close(&fs);
        return -1;
    }
    pic_close(&fs);
    return 0;
}

/* pic usage --lapse --all [--json]: the lapse savings pooled over every journal pic.sqlite lists. A workspace
 * whose journal is gone, locked or not a pic journal is counted as skipped, never an error. */
static int usage_lapse_all(int json) {
    char err[256] = "";
    sqlite3 *u = pic_userdb(err, sizeof err), **dbs = NULL;
    sqlite3_stmt *q = NULL;
    size_t n = 0;
    int skipped = 0, rc;
    if (!u || sqlite3_prepare_v2(u, "SELECT journal FROM picu_workspace ORDER BY last_used_ms DESC", -1, &q, NULL) != SQLITE_OK) {
        fprintf(stderr, "pic: %s\n", u ? sqlite3_errmsg(u) : err);
        return 1;
    }
    while (sqlite3_step(q) == SQLITE_ROW) {
        const char *path = (const char *)sqlite3_column_text(q, 0);
        sqlite3 *db = NULL, **grown;
        if (!path || access(path, R_OK) != 0 ||
            sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, pic_platform_get()->vfs) != SQLITE_OK ||
            !(grown = realloc(dbs, (n + 1) * sizeof *dbs))) {
            sqlite3_close(db);
            skipped++;
            continue;
        }
        sqlite3_busy_timeout(db, 1000);
        dbs = grown;
        dbs[n++] = db;
    }
    sqlite3_finalize(q);
    rc = pic_lapse_report_dbs(dbs, n, skipped, json, stdout);
    for (size_t k = 0; k < n; k++) {
        sqlite3_close(dbs[k]);
    }
    free(dbs);
    return rc == 0 ? 0 : 1;
}

int main(int argc, char **argv) {
    const char *db = NULL, *workspace = NULL, *model = NULL, *tui_mode = NULL, *theme = NULL, *harness_opt = NULL, *portal_opt = NULL;
    char cwd[PATH_MAX], db_path[PATH_MAX], claude_cwd[PATH_MAX];
    const char *claude_path = NULL, *claude_until = NULL, *claude_url = NULL;
    int claude_count = 0;
    int exec_seconds = 600;
    struct stat st;
    pic_store s;
    int i = 1, rc = 0, dashdash = 0, rpc_mode = 0, acp_mode = 0, acp_db_explicit = 0;
    const char *rpc_session = NULL, *session_id = NULL, *mode = NULL;
    const char *acp_provider_script = NULL, *acp_provider_url = NULL;
    int resume_pick = 0, no_session = 0;
    const char *system_replace = NULL, *system_append[PIC_SYSTEM_APPEND_MAX];
    size_t system_nappend = 0;
    char *print_argv[] = {"ask", NULL};
    const char *tools_opt = NULL, *exclude_opt = NULL;
    int no_tools_opt = 0, no_builtin_opt = 0, no_mcp_opt = 0, strict_mcp_opt = 0;
    const char *mcp_config_opt[16]; /* --mcp-config, Claude Code's: files or JSON of mcpServers */
    size_t mcp_config_n = 0;
    int offline_opt = 0, trust_opt = -1, verbose_opt = 0;
    int no_skills_opt = 0, no_prompts_opt = 0, no_context_opt = 0, no_themes_opt = 0;
    int list_models_opt = 0;
    const char *list_models_filter = NULL, *provider_opt = NULL, *fork_opt = NULL;
    const char *skill_opt[PIC_SKILLS_EXTRA_MAX];
    static char skill_buf[PIC_SKILLS_EXTRA_MAX][PATH_MAX];
    size_t skill_n = 0;
    const char *prompt_opt[PIC_PROMPTS_EXTRA_MAX];
    static char prompt_buf[PIC_PROMPTS_EXTRA_MAX][PATH_MAX];
    size_t prompt_n = 0;
    const char *models_opt[128];
    static char models_buf[8192];
    size_t models_n = 0, models_used = 0;
    int models_given = 0;
    /* A codemode script's worker: no environment, no journal, descriptor 3 its socket (codemode.c). */
    if (argc == 2 && strcmp(argv[1], "__codemode-worker") == 0) {
        return pic_codemode_worker();
    }
    /* A test (test/run-logged.sh sets this) never reaches the account's own ~/.pic. */
    if (getenv("PIC_TEST_PRIVATE_HOME") && pic_host_own_home()) {
        fputs("pic: PIC_TEST_PRIVATE_HOME is set and HOME is your own home directory: a test must set a private HOME\n",
              stderr);
        return 70;
    }
    /* A reader that goes away (a closed pipe) does not stop a run. */
    (void)signal(SIGPIPE, SIG_IGN);
    /* Pin main-thread identity before any worker thread can be created. */
    pic_main_thread_mark();
    { /* the terminal's token for its children: theirs alone, not their tools' */
        const char *owner = getenv("PIC_HOOK_OWNER");
        (void)snprintf(main_hook_owner, sizeof main_hook_owner, "%s", owner ? owner : "");
        (void)unsetenv("PIC_HOOK_OWNER");
    }
    { /* what starts this process's conversations: said by the pic that started it, else a person when
       * one is at a terminal; neither passes on to what it starts (pic_session_env says that) */
        static const char *const known[] = {"person", "phone", "agent", "wake", "headless"};
        const char *origin = getenv("PIC_ORIGIN"), *parent = getenv("PIC_PARENT"), *chosen = NULL;
        for (size_t k = 0; origin && k < sizeof known / sizeof known[0]; k++) {
            chosen = strcmp(origin, known[k]) == 0 ? known[k] : chosen;
        }
        if (!chosen) {
            chosen = isatty(STDIN_FILENO) && isatty(STDERR_FILENO) ? "person" : "headless";
        }
        pic_store_origin(chosen, strcmp(chosen, "agent") == 0 ? parent : NULL);
        (void)unsetenv("PIC_ORIGIN");
        (void)unsetenv("PIC_PARENT");
    }
    pic_cred_adopt(); /* the master key a parent pic handed over, before anything can spawn */
    pic_host_ensure_path(0); /* detached/daemon callers may pass an unset or empty PATH */
    pic_cred_offer_register(offer_keeper); /* after a typed passphrase: offer to stop asking for it */
    pic_cred_oauth_register(pic_oauth_ops()); /* the subscription sign-ins (oauth_*.c) */
    pic_cred_health_register(&pic_keyhealth_ops); /* what a refusal means for the key (keyhealth.c) */
    pic_model_source_register(&pic_models_source); /* what a model name means, and its price (models.c) */
    pic_image_codec_register(&pic_image_codec); /* pure-C11 image decode/scale/encode (image_codec.c) */
    /* the wire APIs (provider_*.c): request building, stream decoding, id rules, shapes, cache lifetimes */
    (void)pic_provider_register(&pic_anthropic_adapter);
    (void)pic_provider_register(&pic_chat_adapter);
    (void)pic_provider_register(&pic_responses_adapter);
    (void)pic_provider_register(&pic_gemini_adapter);
    /* the bundled tools, after core's read, bash, edit and write: grep, find, ls (search.c), send_message (peer.c) */
    for (size_t t = 0; t < PIC_SEARCH_NTOOLS; t++) {
        (void)pic_tool_register(&pic_search_tools[t]);
    }
    (void)pic_tool_register(&pic_peer_tool);
    (void)pic_tool_register(&pic_webfetch_tool); /* a public page's text, on by default (webfetch.c) */
    (void)pic_tool_register(&pic_websearch_tool); /* a web search through Brave, on by default (websearch.c) */
    (void)pic_tool_register(&pic_wake_tool); /* loops, monitors and goals the model starts (goal.c) */
    pic_subagent_register_tools(); /* agent, agent_inspect, agent_steer, agent_stop, agent_permission (subagent.c) */
    (void)pic_tool_register(&pic_alpha_tool); /* zit alpha structural clone search and semantic blame/log, off by default (alpha.c) */
    (void)pic_tool_register(&pic_rosetta_tool); /* unified rosetta CLI (query, drift-spec, intent, edit, pnvi-check, ci-gate, precompile), off by default (rosetta.c) */
    (void)pic_tool_register(&pic_codemode_tool); /* scripts that call the other tools, off by default (codemode.c) */
#ifdef PIC_FAULTS
    main_test_tool_register();
#endif
    if (argc > 1 && strcmp(argv[1], "help") == 0) { /* the manual, compiled in */
        return pic_help_command(argc - 2, argv + 2);
    }
    for (int h = 1; h < argc; h++) { /* --help anywhere among the options */
        if (strcmp(argv[h], "--help") == 0 || strcmp(argv[h], "-h") == 0) {
            print_usage(stdout);
            return 0;
        }
        if (strcmp(argv[h], "--version") == 0 || strcmp(argv[h], "-v") == 0) {
            char version[32];
            pic_version(version, sizeof version);
            printf("pic %s\n", version);
            return 0;
        }
        if (argv[h][0] != '-') {
            break;
        }
    }
    while (i < argc && (strcmp(argv[i], "--json") == 0 || strcmp(argv[i], "--stream") == 0 ||
                        strcmp(argv[i], "--commands") == 0 || strcmp(argv[i], "--hold-key-failures") == 0 ||
                        tool_switch(argv[i]))) {
        if (strcmp(argv[i], "--hold-key-failures") == 0) {
            hold_key_failures_opt = 1;
        } else if (strcmp(argv[i], "--json") == 0 || strcmp(argv[i], "--stream") == 0 || strcmp(argv[i], "--commands") == 0) {
            *(strcmp(argv[i], "--json") == 0 ? &json_events : strcmp(argv[i], "--stream") == 0 ? &force_stream : &main_commands) = 1;
        } else {
            *(tool_switch(argv[i]) == 1   ? &no_tools_opt
              : tool_switch(argv[i]) == 2 ? &no_builtin_opt
              : tool_switch(argv[i]) == 3 ? &no_mcp_opt
                                          : &strict_mcp_opt) = 1;
        }
        i++;
    }
    while (i < argc &&
           (strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "-n") == 0 ||
            strncmp(argv[i], "--", 2) == 0 || tool_option(argv[i]) || tool_switch(argv[i]) || session_switch(argv[i]) ||
            run_switch(argv[i])) &&
           (i + 1 < argc || strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--print") == 0 || strcmp(argv[i], "-c") == 0 ||
            strcmp(argv[i], "--continue") == 0 || strcmp(argv[i], "--") == 0 || strcmp(argv[i], "--list-models") == 0 ||
            strcmp(argv[i], "--json") == 0 || strcmp(argv[i], "--stream") == 0 || strcmp(argv[i], "--commands") == 0 ||
            strcmp(argv[i], "--hold-key-failures") == 0 || strcmp(argv[i], "--name") == 0 || strcmp(argv[i], "-n") == 0 ||
            tool_switch(argv[i]) || session_switch(argv[i]) || run_switch(argv[i]))) {
        if (strcmp(argv[i], "--") == 0) { /* what follows is messages and files, whatever it looks like */
            i++;
            dashdash = 1;
            break;
        }
        if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--continue") == 0) { /* Pi: the latest session */
            if (!rpc_session) {
                rpc_session = "latest";
            }
            i++;
            continue;
        }
        if (session_switch(argv[i])) {
            if (argv[i][1] == 'r' || argv[i][2] == 'r') { /* -r, --resume */
                resume_pick = 1;
            } else {
                no_session = 1;
            }
            i++;
            continue;
        }
        if (run_switch(argv[i])) {
            switch (run_switch(argv[i])) {
            case 1: offline_opt = 1; break;
            case 2: trust_opt = 1; break;
            case 3: trust_opt = 0; break;
            case 4: no_skills_opt = 1; break;
            case 5: no_prompts_opt = 1; break;
            case 6: no_context_opt = 1; break;
            case 7: no_themes_opt = 1; break;
            case 8: verbose_opt = 1; break;
            }
            i++;
            continue;
        }
        if (strcmp(argv[i], "--list-models") == 0) {
            list_models_opt = 1;
            i++;
            if (i < argc && argv[i][0] != '-' && argv[i][0] != '@') {
                list_models_filter = argv[i++];
            }
            continue;
        }
        if (strcmp(argv[i], "--name") == 0 || strcmp(argv[i], "-n") == 0) {
            if (i + 1 >= argc || !trim_name(argv[i + 1], name_opt_buf, sizeof name_opt_buf)) {
                fputs("pic: --name requires a non-empty value\n", stderr);
                return 2;
            }
            name_opt = name_opt_buf;
            i += 2;
            continue;
        }
        if (strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--print") == 0) { /* Pi: a message may follow */
            print_mode = 1;
            i++;
            if (i < argc && argv[i][0] != '@' && (argv[i][0] != '-' || strncmp(argv[i], "---", 3) == 0)) {
                if (print_add(print_messages, &print_nmessages, argv[i++]) != 0) {
                    return 2;
                }
            }
            continue;
        }
        if (strcmp(argv[i], "--json") == 0 || strcmp(argv[i], "--stream") == 0 || strcmp(argv[i], "--commands") == 0) {
            *(strcmp(argv[i], "--json") == 0 ? &json_events : strcmp(argv[i], "--stream") == 0 ? &force_stream : &main_commands) = 1;
            i++;
            continue;
        }
        if (strcmp(argv[i], "--hold-key-failures") == 0) {
            hold_key_failures_opt = 1;
            i++;
            continue;
        }
        if (tool_switch(argv[i])) {
            *(tool_switch(argv[i]) == 1   ? &no_tools_opt
              : tool_switch(argv[i]) == 2 ? &no_builtin_opt
              : tool_switch(argv[i]) == 3 ? &no_mcp_opt
                                          : &strict_mcp_opt) = 1;
            i++;
            continue;
        }
        if (tool_option(argv[i]) == 1) {
            tools_opt = argv[i + 1];
            i += 2;
            continue;
        }
        if (tool_option(argv[i]) == 2) {
            exclude_opt = argv[i + 1];
            i += 2;
            continue;
        }
        if (strcmp(argv[i], "--mcp-config") == 0) {
            if (mcp_config_n >= sizeof mcp_config_opt / sizeof mcp_config_opt[0]) {
                fputs("pic: at most 16 --mcp-config\n", stderr);
                return 2;
            }
            mcp_config_opt[mcp_config_n++] = argv[i + 1];
            i += 2;
            continue;
        }
        if (strcmp(argv[i], "--skill") == 0) {
            if (skill_n >= PIC_SKILLS_EXTRA_MAX) {
                fputs("pic: too many --skill paths\n", stderr);
                return 2;
            }
            if (resolve_cli_path(argv[i + 1], skill_buf[skill_n], sizeof skill_buf[skill_n]) != 0) {
                fprintf(stderr, "pic: --skill: invalid path %s\n", argv[i + 1]);
                return 2;
            }
            skill_opt[skill_n] = skill_buf[skill_n];
            skill_n++;
            i += 2;
            continue;
        }
        if (strcmp(argv[i], "--prompt-template") == 0) {
            if (prompt_n >= PIC_PROMPTS_EXTRA_MAX) {
                fputs("pic: too many --prompt-template paths\n", stderr);
                return 2;
            }
            if (resolve_cli_path(argv[i + 1], prompt_buf[prompt_n], sizeof prompt_buf[prompt_n]) != 0) {
                fprintf(stderr, "pic: --prompt-template: invalid path %s\n", argv[i + 1]);
                return 2;
            }
            prompt_opt[prompt_n] = prompt_buf[prompt_n];
            prompt_n++;
            i += 2;
            continue;
        }
        if (strcmp(argv[i], "--models") == 0) {
            models_given = 1;
            if (add_model_patterns(argv[i + 1], models_opt, &models_n, sizeof models_opt / sizeof models_opt[0], models_buf,
                                   &models_used, sizeof models_buf) != 0) {
                fputs("pic: too many --models patterns\n", stderr);
                return 2;
            }
            i += 2;
            continue;
        }
        if (strcmp(argv[i], "--db") == 0) {
            db = argv[i + 1];
        } else if (strcmp(argv[i], "--workspace") == 0) {
            workspace = argv[i + 1];
        } else if (strcmp(argv[i], "--provider") == 0) {
            if (!valid_provider_name(argv[i + 1])) {
                fprintf(stderr, "pic: --provider: invalid provider name \"%s\"\n", argv[i + 1]);
                return 2;
            }
            provider_opt = argv[i + 1];
        } else if (strcmp(argv[i], "--model") == 0) {
            model = argv[i + 1];
            model_flag = model;
        } else if (strcmp(argv[i], "--fork") == 0) {
            if (!argv[i + 1][0]) {
                fputs("pic: --fork requires a conversation id\n", stderr);
                return 2;
            }
            fork_opt = argv[i + 1];
        } else if (strcmp(argv[i], "--thinking") == 0) {
            if (pic_thinking_index(argv[i + 1]) < 0) {
                char list[128];
                level_names(list, sizeof list, pic_thinking_names, PIC_THINKING_LEVELS);
                fprintf(stderr, "pic: unknown thinking level %s (%s)\n", argv[i + 1], list);
                return 2;
            }
            thinking_opt = argv[i + 1];
        } else if (strcmp(argv[i], "--context-window") == 0) {
            char *end = NULL;
            long v = strtol(argv[i + 1], &end, 10);
            if (!end || *end || v < 0) {
                return usage();
            }
            context_window = v;
        } else if (strcmp(argv[i], "--passphrase-fd") == 0) {
            char *end = NULL;
            long fd = strtol(argv[i + 1], &end, 10);
            if (!end || *end || fd < 0 || fd > 65535 || fcntl((int)fd, F_GETFD) < 0) {
                fprintf(stderr, "pic: --passphrase-fd: %s is not an open descriptor\n", argv[i + 1]);
                return 2;
            }
            (void)fcntl((int)fd, F_SETFD, FD_CLOEXEC); /* nothing pic runs inherits it */
            pic_cred_passphrase_fd((int)fd);
        } else if (strcmp(argv[i], "--key") == 0) {
            char why[160];
            if (strcmp(argv[i + 1], "default") != 0 && strcmp(argv[i + 1], "env") != 0 && strcmp(argv[i + 1], "file") != 0 &&
                pic_cred_label_check(argv[i + 1], why, sizeof why) != 0) {
                fprintf(stderr, "pic: --key: %s\n", why);
                return 2;
            }
            key_opt = argv[i + 1];
        } else if (strcmp(argv[i], "--trial") == 0) {
            trial_opt = argv[i + 1];
        } else if (strcmp(argv[i], "--permission-mode") == 0) {
            if (!pic_perm_valid(argv[i + 1])) {
                fprintf(stderr, "pic: --permission-mode is %s, not %s\n", PIC_PERM_MODES, argv[i + 1]);
                return 2;
            }
            permission_opt = argv[i + 1];
        } else if (strcmp(argv[i], "--max-requests") == 0) {
            max_requests_opt = argv[i + 1];
        } else if (strcmp(argv[i], "--lapse") == 0) {
            lapse_opt = argv[i + 1];
        } else if (strcmp(argv[i], "--lapse-seconds") == 0) {
            lapse_seconds_opt = argv[i + 1];
        } else if (strcmp(argv[i], "--lapse-floor") == 0) {
            lapse_floor_opt = argv[i + 1];
        } else if (strcmp(argv[i], "--system-prompt") == 0) {
            system_replace = argv[i + 1];
        } else if (strcmp(argv[i], "--append-system-prompt") == 0) {
            if (system_nappend >= PIC_SYSTEM_APPEND_MAX) {
                fputs("pic: too many --append-system-prompt\n", stderr);
                return 2;
            }
            system_append[system_nappend++] = argv[i + 1];
        } else if (strcmp(argv[i], "--mode") == 0) {
            if (strcmp(argv[i + 1], "rpc") != 0 && strcmp(argv[i + 1], "json") != 0 && strcmp(argv[i + 1], "text") != 0) {
                fprintf(stderr, "pic: Invalid mode \"%s\". Valid values: text, json, rpc\n", argv[i + 1]);
                return 2;
            }
            mode = argv[i + 1]; /* the last one wins, as in Pi */
        } else if (strcmp(argv[i], "--session") == 0) {
            rpc_session = argv[i + 1];
        } else if (strcmp(argv[i], "--session-id") == 0) {
            session_id = argv[i + 1];
        } else if (strcmp(argv[i], "--tui-mode") == 0) {
            if (strcmp(argv[i + 1], "regular") != 0 && strcmp(argv[i + 1], "fullscreen") != 0) {
                fprintf(stderr, "pic: Invalid TUI mode \"%s\". Valid values: regular, fullscreen\n", argv[i + 1]);
                return 2;
            }
            tui_mode = argv[i + 1];
        } else if (strcmp(argv[i], "--theme") == 0 || strcmp(argv[i], "--use-theme") == 0) {
            theme = argv[i + 1]; /* a name, or light/dark; a theme nobody defines is reported and system is used */
        } else if (strcmp(argv[i], "--harness") == 0) {
            if (!argv[i + 1][0]) {
                fputs("pic: --harness requires a harness name\n", stderr);
                return 2;
            }
            harness_opt = argv[i + 1];
        } else if (strcmp(argv[i], "--portal") == 0) {
            if (!argv[i + 1][0]) {
                fputs("pic: --portal requires a portal id\n", stderr);
                return 2;
            }
            portal_opt = argv[i + 1];
        } else if (strcmp(argv[i], "--exec-timeout") == 0) {
            char *end = NULL;
            long v = strtol(argv[i + 1], &end, 10);
            if (!end || *end || v < 1 || v > 86400) {
                return usage();
            }
            exec_seconds = (int)v;
        } else {
            fprintf(stderr, "pic: unknown option %s\n", argv[i]);
            return usage();
        }
        i += 2;
    }
    if (offline_opt) {
        pic_offline_override(1);
    }
    if (models_given) {
        if (models_n == 0) {
            fputs("pic: --models requires at least one pattern\n", stderr);
            return 2;
        }
        pic_scoped_override(models_opt, models_n);
    }
    if (list_models_opt) {
        if (i < argc) {
            return usage();
        }
        return list_models_run(json_events, 0, 0, list_models_filter, provider_opt);
    }
    if (provider_opt) {
        static char provider_model[320];
        size_t plen;
        if (!model) {
            fprintf(stderr, "pic: --provider requires --model (for example: --provider %s --model ID)\n", provider_opt);
            return 2;
        }
        plen = strlen(provider_opt);
        if (!(strncmp(model, provider_opt, plen) == 0 && model[plen] == '/')) {
            if (snprintf(provider_model, sizeof provider_model, "%s/%s", provider_opt, model) >= (int)sizeof provider_model) {
                fputs("pic: --provider/--model name is too long\n", stderr);
                return 2;
            }
            model = model_flag = provider_model;
        }
    }
    if (mode && strcmp(mode, "rpc") == 0) {
        rpc_mode = 1;
    } else if (mode && strcmp(mode, "json") == 0) { /* Pi: print mode with JSON events, -p or not */
        print_mode = 1;
        json_events = 1;
    }
    if (fork_opt) {
        const char *with = no_session    ? "--no-session"
                           : resume_pick ? "--resume"
                           : session_id  ? "--session-id"
                           : rpc_session ? (strcmp(rpc_session, "latest") == 0 ? "--continue" : "--session")
                                         : NULL;
        if (with) {
            fprintf(stderr, "pic: --fork cannot be combined with %s\n", with);
            return 2;
        }
    }
    if (session_id) { /* Pi's validateSessionIdFlags */
        const char *with = resume_pick ? "--resume" : rpc_session ? (strcmp(rpc_session, "latest") == 0 ? "--continue" : "--session") : NULL;
        if (with) {
            fprintf(stderr, "pic: --session-id cannot be combined with %s\n", with);
            return 2;
        }
        if (!valid_session_id(session_id)) {
            fputs("pic: Session id must be non-empty, contain only alphanumeric characters, '-', '_', and '.', and start and "
                  "end with an alphanumeric character\n", stderr);
            return 2;
        }
    }
    if (no_session) { /* Pi: --no-session wins; there is nothing to continue or pick from */
        rpc_session = NULL;
        resume_pick = 0;
    }
    if (resume_pick && (print_mode || rpc_mode)) {
        fputs("pic: --resume picks a conversation in the terminal interface; with -p use -c or --session ID\n", stderr);
        return 2;
    }
    /* A leftover option (an unknown one, or one missing its value) is an error
     * before anything is opened: a typo must not create a journal here. */
    if (print_mode) { /* the rest are messages and @files (and the output flags), in any order */
        for (; i < argc; i++) {
            if (!dashdash && (strcmp(argv[i], "--json") == 0 || strcmp(argv[i], "--stream") == 0)) {
                *(argv[i][2] == 'j' ? &json_events : &force_stream) = 1;
            } else if (!dashdash && argv[i][0] == '-' && argv[i][1]) {
                fprintf(stderr, "pic: unknown option %s\n", argv[i]);
                return usage();
            } else if (print_add(argv[i][0] == '@' ? print_files : print_messages, argv[i][0] == '@' ? &print_nfiles : &print_nmessages,
                                 argv[i][0] == '@' ? argv[i] + 1 : argv[i]) != 0) {
                return 2;
            }
        }
        if (main_commands) {
            fputs("pic: --commands takes Pi's command lines on stdin for ask or run, with --json\n", stderr);
            return usage();
        }
        argv = print_argv; /* from here on it is the ask command */
        argc = 1;
        i = 0;
    } else if (rpc_mode) { /* pic --mode rpc [-c | --continue] */
        if (i < argc && (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--continue") == 0) && !rpc_session) {
            if (fork_opt) {
                fputs("pic: --fork cannot be combined with --continue\n", stderr);
                return 2;
            }
            rpc_session = "latest";
            i++;
        }
        if (i < argc || main_commands) {
            fputs("pic: --mode rpc takes no command: Pi's RPC commands come on stdin\n", stderr);
            return usage();
        }
        json_events = 1;
    } else if (fork_opt && i < argc && strcmp(argv[i], "tui") != 0 && strcmp(argv[i], "ask") != 0) {
        fputs("pic: --fork is for the terminal, -p, ask and --mode rpc\n", stderr);
        return 2;
    } else if ((rpc_session || resume_pick || session_id) && i < argc) {
        fputs("pic: --session, -c, -r and --session-id before a command are for the terminal, -p and --mode rpc "
              "(ask --session ID continues one)\n", stderr);
        return usage();
    } else if (i < argc && argv[i][0] == '-') {
        fprintf(stderr, "pic: unknown option %s\n", argv[i]);
        return usage();
    }
    if (!print_mode && !rpc_mode && i < argc && strcmp(argv[i], "acp") == 0) {
        acp_mode = 1;
        for (int k = i + 1; k < argc; k++) {
            const char *opt = argv[k];
            if (is_help_flag(opt)) {
                fputs("usage: pic acp [-C DIR] [--db PATH] [--model MODEL] [--thinking LEVEL]\n"
                      "               [--permission-mode MODE] [--tools LIST] [--exclude-tools LIST]\n"
                      "               [--no-tools] [--no-builtin-tools] [--exec-timeout SECONDS]\n"
                      "               [--provider-script FILE] [--provider-url URL]\n"
                      "Serve ACP v1 JSON-RPC 2.0 over stdio.\n",
                      stdout);
                return 0;
            }
            if (tool_switch(opt)) {
                *(tool_switch(opt) == 1   ? &no_tools_opt
                  : tool_switch(opt) == 2 ? &no_builtin_opt
                  : tool_switch(opt) == 3 ? &no_mcp_opt
                                          : &strict_mcp_opt) = 1;
                continue;
            }
            {
                int known_val = strcmp(opt, "-C") == 0 || strcmp(opt, "--workspace") == 0 ||
                                strcmp(opt, "--db") == 0 || strcmp(opt, "--model") == 0 ||
                                strcmp(opt, "--thinking") == 0 || strcmp(opt, "--permission-mode") == 0 ||
                                strcmp(opt, "--provider-script") == 0 || strcmp(opt, "--provider-url") == 0 ||
                                strcmp(opt, "--max-requests") == 0 || strcmp(opt, "--exec-timeout") == 0 ||
                                tool_option(opt) != 0;
                if (!known_val) {
                    fprintf(stderr, "pic: pic acp: unknown option %s\n", opt);
                    return usage();
                }
                if (k + 1 >= argc) {
                    fprintf(stderr, "pic: pic acp: missing value for %s\n", opt);
                    return usage();
                }
            }
            if (strcmp(opt, "-C") == 0 || strcmp(opt, "--workspace") == 0) {
                workspace = argv[++k];
            } else if (strcmp(opt, "--db") == 0) {
                db = argv[++k];
            } else if (strcmp(opt, "--model") == 0) {
                model = model_flag = argv[++k];
            } else if (strcmp(opt, "--thinking") == 0) {
                const char *tv = argv[++k];
                if (pic_thinking_index(tv) < 0) {
                    char list[128];
                    level_names(list, sizeof list, pic_thinking_names, PIC_THINKING_LEVELS);
                    fprintf(stderr, "pic: unknown thinking level %s (%s)\n", tv, list);
                    return 2;
                }
                thinking_opt = tv;
            } else if (strcmp(opt, "--permission-mode") == 0) {
                const char *pv = argv[++k];
                if (!pic_perm_valid(pv)) {
                    fprintf(stderr, "pic: --permission-mode is %s, not %s\n", PIC_PERM_MODES, pv);
                    return 2;
                }
                permission_opt = pv;
            } else if (strcmp(opt, "--provider-script") == 0) {
                acp_provider_script = argv[++k];
            } else if (strcmp(opt, "--provider-url") == 0) {
                acp_provider_url = argv[++k];
            } else if (strcmp(opt, "--max-requests") == 0) {
                max_requests_opt = argv[++k];
            } else if (strcmp(opt, "--exec-timeout") == 0) {
                char *end = NULL;
                long v = strtol(argv[++k], &end, 10);
                if (!end || *end || v < 1 || v > 86400) {
                    return usage();
                }
                exec_seconds = (int)v;
            } else if (tool_option(opt) == 1) {
                tools_opt = argv[++k];
            } else if (tool_option(opt) == 2) {
                exclude_opt = argv[++k];
            }
        }
    }
    pic_system_prompt_args(system_replace, system_append, system_nappend);
    pic_context_files_disable(no_context_opt);
    pic_skills_configure(no_skills_opt, skill_opt, skill_n);
    pic_prompts_configure(no_prompts_opt, prompt_opt, prompt_n);
    pic_tool_read_observer(pic_skills_note_read); /* a read of a skill's file counts as a use */
    if (bench_options() != 0) {
        return 2;
    }
    pic_mcp_pipe_register(&pic_mcp_host_pipes); /* stdio MCP servers, as programs (mcp_stdio.c) */
#if !defined(PIC_NOOS_ACP) && !defined(PIC_CODEMODE_INPROC)
    pic_acp_pipe_register(&pic_acp_host_pipes); /* stdio ACP harnesses, as programs (acp_stdio.c) */
#endif
    if (mcp_config_n || strict_mcp_opt) { /* --mcp-config's servers for this run (mcp.c) */
        char err[PIC_ERR_CAP];
        if (pic_mcp_configs(mcp_config_opt, mcp_config_n, strict_mcp_opt, err, sizeof err) != 0) {
            fprintf(stderr, "pic: %s\n", err);
            return 2;
        }
    }
    { /* Pi's tool selection: --tools, --exclude-tools, --no-tools, --no-builtin-tools, the defaultTools setting */
        char *saved = setting("defaultTools"), err[256];
        int bad = pic_toolset_configure(tools_opt, exclude_opt, no_tools_opt, no_builtin_opt, saved, err, sizeof err);
        free(saved);
        if (bad) {
            fprintf(stderr, "pic: %s\n", err);
            return 2;
        }
    }
    if (main_commands && (!json_events || i >= argc || (strcmp(argv[i], "ask") != 0 && strcmp(argv[i], "run") != 0))) {
        fputs("pic: --commands takes Pi's command lines on stdin for ask or run, with --json\n", stderr);
        return usage();
    }
    /* The model: --model, else the default saved with pic models --default (or a pick
     * in the terminal interface), else pic's own. */
    static char default_saved[256];
    {
        char *def = setting("defaultModel");
        (void)snprintf(default_saved, sizeof default_saved, "%s", def && *def ? def : default_model);
        free(def);
    }
    if (model && !strchr(model, '/')) { /* a profile's name: its model, and its key and level unless given */
        static char pmodel[200], pkey[PIC_CRED_LABEL_CAP], plevel[16];
        if (pic_profile_get(model, pmodel, sizeof pmodel, pkey, sizeof pkey, plevel, sizeof plevel)) {
            model = model_flag = pmodel;
            if (!key_opt && pkey[0]) {
                key_opt = pkey;
            }
            if (!thinking_opt && plevel[0]) { /* the nearest level the model takes, as a model switch does */
                pic_model pm;
                char perr[PIC_ERR_CAP];
                thinking_opt = pic_model_resolve(pmodel, &pm, perr, sizeof perr) == 0 ? pic_model_thinking_clamp(&pm, plevel) : plevel;
            }
        }
    }
    if (!model) {
        static char saved[256];
        initial_model(saved, sizeof saved, model_why, sizeof model_why);
        model = saved;
    } else {
        (void)snprintf(model_why, sizeof model_why, "from --model");
    }
    {
        char self[PATH_MAX];
        self_path(argv[0], self, sizeof self);
        pic_peer_self(self);              /* a peer's wake, and a loop's fire, runs this pic */
        pic_acp_set_self_exe(self);       /* built-in "pic" ACP harness runs [self, "acp", ...] */
        pic_wake_starter(pic_peer_start); /* a fire nobody works gets a pic run */
        pic_wake_monitors(&pic_monitor_ops); /* a monitor's command, detached */
    }
    if (i < argc && strcmp(argv[i], "remote") == 0) { /* remote control through the relay */
        char self[PATH_MAX];
        pic_remote_options ro;
        self_path(argv[0], self, sizeof self);
        ro.self = self;
        ro.show_qr = remote_show_qr;
        ro.ask = remote_ask;
        ro.initial_model = remote_initial_model;
        ro.policy = &pic_compact_policy;
        pic_store_role("pic remote", 1); /* it closes a journal a newer pic waits to migrate */
        pic_store_origin("phone", NULL); /* what it starts, a phone asked for */
        (void)setenv("PIC_ORIGIN", "phone", 1);
        return pic_remote_main(&ro, argc - i - 1, argv + i + 1);
    }
    /* -p and ask with no --model may go on with a conversation's own model: --key waits for it */
    if (key_opt && (model_flag || !(print_mode || (i < argc && strcmp(argv[i], "ask") == 0))) && apply_key_opt(model) != 0) {
        return 2;
    }
    if (i < argc && strcmp(argv[i], "ps") == 0) { /* picu_proc in ~/.pic/pic.sqlite */
        int prc = pic_ps_command(argc - i - 1, argv + i + 1);
        char path[PATH_MAX];
        pic_store w;
        /* beside them, this workspace's loops, monitors and goals, when it has a journal */
        if (prc == 0 && argc - i == 1 && (db || snprintf(path, sizeof path, "%s/.pic/journal.sqlite", workspace ? workspace : ".") < (int)sizeof path) &&
            access(db ? db : path, F_OK) == 0) {
            if (pic_open_narrow(&w, db ? db : path) == 0) {
                (void)print_wakes(&w, NULL, 0, 0, "loops, monitors and goals in this workspace:");
            }
            pic_close(&w);
        }
        return prc;
    }
    if (i < argc && strcmp(argv[i], "usage") == 0) { /* usage --lapse --all [--json], the flags in any order */
        if (argc - i >= 2 && is_help_flag(argv[i + 1])) {
            fputs("usage: pic usage --by-trial [--json]\n"
                  "       pic usage --by-tool [--json]\n"
                  "       pic usage --by-wake [--json]\n"
                  "       pic usage --lapse [--all] [--json]\n",
                  stdout);
            return 0;
        }
        int has_lapse = 0, has_all = 0, has_json = 0, other = 0;
        for (int a = i + 1; a < argc; a++) {
            has_lapse |= strcmp(argv[a], "--lapse") == 0;
            has_all |= strcmp(argv[a], "--all") == 0;
            has_json |= strcmp(argv[a], "--json") == 0;
            other |= strcmp(argv[a], "--lapse") != 0 && strcmp(argv[a], "--all") != 0 && strcmp(argv[a], "--json") != 0;
        }
        if (has_lapse && has_all && !other) {
            return usage_lapse_all(has_json);
        }
    }
    pic_proc_sink_set(&pic_procs_sink);
    pic_procs_init(!json_events);
    if (i < argc && strcmp(argv[i], "profiles") == 0) { /* profile:NAME in ~/.pic/pic.sqlite */
        return profiles_command(argc - i - 1, argv + i + 1);
    }
    if (i < argc && strcmp(argv[i], "models") == 0) {
        return models_command(argc - i - 1, argv + i + 1);
    }
    if (i < argc && strcmp(argv[i], "mcp") == 0 && !(i + 1 < argc && strcmp(argv[i + 1], "serve") == 0)) {
        /* picu_mcp_server in ~/.pic/pic.sqlite; pic mcp serve waits for the tools, below */
        return pic_mcp_command(argc - i - 1, argv + i + 1, workspace);
    }
    if (i < argc && strcmp(argv[i], "endpoints") == 0) { /* picu_endpoint in ~/.pic/pic.sqlite */
        return endpoints_command(argc - i - 1, argv + i + 1);
    }
    if (i < argc && strcmp(argv[i], "harnesses") == 0) { /* picu_harness in ~/.pic/pic.sqlite */
        return harnesses_command(argc - i - 1, argv + i + 1);
    }
    if (i < argc && strcmp(argv[i], "agents") == 0) { /* pic_subagent in the workspace journal */
        char path[PATH_MAX];
        const char *use_db = db;
        if (!use_db) {
            if (snprintf(path, sizeof path, "%s/.pic/journal.sqlite", workspace ? workspace : ".") >= (int)sizeof path) {
                fputs("pic: workspace path is too long\n", stderr);
                return 1;
            }
            use_db = path;
        }
        return agents_command(use_db, argc - i - 1, argv + i + 1);
    }
    if (i < argc && strcmp(argv[i], "projects") == 0) { /* picu_project in ~/.pic/pic.sqlite */
        if (argc - i != 1) {
            return usage();
        }
        if (pic_projects_each(print_project, NULL) != 0) {
            fputs("pic: cannot read ~/.pic/pic.sqlite\n", stderr);
            return 1;
        }
        return 0;
    }
    if (i < argc && strcmp(argv[i], "settings") == 0) { /* stored in ~/.pic/pic.sqlite */
        if (argc - i >= 2 && is_help_flag(argv[i + 1])) {
            fputs("usage: pic settings [--json]\n"
                  "       pic settings KEY [VALUE]\n"
                  "       pic settings --unset KEY\n",
                  stdout);
            return 0;
        }
        if ((argc - i == 1 && json_events) || (argc - i == 2 && strcmp(argv[i + 1], "--json") == 0)) {
            pic_rpc_call call;
            memset(&call, 0, sizeof call);
            if (pic_get_settings_rpc.answer(&call) != 0) {
                fprintf(stderr, "pic: %s\n", call.err[0] ? call.err : "cannot read ~/.pic/pic.sqlite");
                return 1;
            }
            puts(call.data);
            free(call.data);
            return 0;
        }
        if (argc - i == 1) {
            return pic_settings_each(print_setting, NULL) == 0 ? 0 : 1;
        }
        if (argc - i == 2 && argv[i + 1][0] != '-') {
            const pic_setting_def *d = pic_settings_find(argv[i + 1]);
            char *v = d && d->field ? pic_settings_stored(d) : setting(argv[i + 1]);
            if (v) {
                puts(v);
            }
            free(v);
            return v ? 0 : 1;
        }
        if (argc - i == 3) { /* the settings list's keys take only what it allows; a field by its dotted name */
            int unset = strcmp(argv[i + 1], "--unset") == 0;
            const char *key = argv[i + (unset ? 2 : 1)], *value = unset ? NULL : argv[i + 2];
            const pic_setting_def *d = pic_settings_find(key);
            char err[PIC_ERR_CAP] = "";
            int saved = d ? pic_settings_write(d, value, err, sizeof err)
                          : pic_settings_check_object(key, value, err, sizeof err) == 0 ? set_setting(key, value) : -1;
            if (saved != 0) {
                fprintf(stderr, "pic: %s\n", err[0] ? err : "cannot save the setting");
            }
            return saved == 0 ? 0 : 1;
        }
        return usage();
    }
    /* Focused --help / -h for journal subcommands before touching or creating .pic/. */
    if (i + 1 < argc && is_help_flag(argv[i + 1])) {
        if (strcmp(argv[i], "sessions") == 0) {
            fputs("usage: pic sessions [--json] | --all [--json]\n"
                  "       pic sessions archived [--json] | prompts --json\n"
                  "       pic sessions delete ID|NAME... | restore [ID|NAME]\n"
                  "       pic sessions trash [--json] | empty-trash\n",
                  stdout);
            return 0;
        }
        if (strcmp(argv[i], "hooks") == 0) {
            fputs("usage: pic hooks\n"
                  "       pic hooks end REASON\n"
                  "List configured command hooks from ~/.pic/hooks.json and trusted .pic/hooks.json.\n",
                  stdout);
            return 0;
        }
        if (strcmp(argv[i], "loop") == 0) {
            fputs("usage: pic loop [--session ID] [--all] [--json]\n"
                  "       pic loop [--session ID] [EVERY] PROMPT\n"
                  "       pic loop pause|resume|stop|approve|decline ID | fire\n",
                  stdout);
            return 0;
        }
        if (strcmp(argv[i], "remote-control") == 0 || strcmp(argv[i], "rc") == 0) {
            fputs("usage: pic rc [--session ID] [--link | --ssh]\n"
                  "       pic remote-control [--session ID] [--link | --ssh]\n"
                  "Show the phone pairing link and QR code, or ssh command, for a conversation.\n",
                  stdout);
            return 0;
        }
        if (strcmp(argv[i], "doctor") == 0) {
            fputs("usage: pic doctor [--json]\n"
                  "Inspect and migrate the workspace journal, stopping older pic processes holding it.\n",
                  stdout);
            return 0;
        }
    }
    /* No command: the line mode, when a person is at a terminal. */
    if (i >= argc && !rpc_mode && !(isatty(STDIN_FILENO) && isatty(STDOUT_FILENO))) {
        if (harness_opt) {
            fputs("pic: --harness requires a terminal\n", stderr);
            return 2;
        }
        if (portal_opt) {
            fputs("pic: --portal requires a terminal\n", stderr);
            return 2;
        }
        return usage();
    }
    /* import --claude: the transcript's cwd is the workspace unless one is named. */
    if (i < argc && strcmp(argv[i], "import") == 0 && argc - i >= 3 && strcmp(argv[i + 1], "--claude") == 0) {
        claude_path = argv[i + 2];
        for (int k = i + 3; k < argc; k += 2) {
            if (strcmp(argv[k], "--count") == 0) {
                claude_count = 1;
                k--;
            } else if (k + 1 >= argc) {
                return usage();
            } else if (strcmp(argv[k], "--api-url") == 0) {
                claude_url = argv[k + 1];
            } else if (strcmp(argv[k], "--until") == 0) {
                claude_until = argv[k + 1];
            } else if (strcmp(argv[k], "--workspace") == 0) {
                workspace = argv[k + 1];
            } else {
                return usage();
            }
        }
        if (!workspace) {
            char err[PATH_MAX + 64];
            if (pic_claude_cwd(claude_path, claude_until, claude_cwd, sizeof claude_cwd, err, sizeof err) != 0) {
                fprintf(stderr, "pic: %s\n", err);
                return 1;
            }
            workspace = claude_cwd;
        }
    }
    if (!workspace) {
        if (!getcwd(cwd, sizeof cwd)) {
            fprintf(stderr, "pic: cannot read the current directory\n");
            return 1;
        }
        workspace = cwd;
    }
    if (trust_opt >= 0) {
        pic_trust_override(workspace, trust_opt);
    }
    if (!no_mcp_opt) {
        (void)pic_mcp_register(workspace); /* the MCP servers' tools, from their saved lists (mcp.c) */
    }
    (void)pic_tool_register(&pic_toolsearch_tool); /* on when some of those are deferred (toolsearch.c) */
    pic_codemode_prepare(); /* its description and catalog: the tools now in play, MCP's included */
    pic_inbox_starter(pic_peer_wake, workspace); /* a prompt sent as a run let go gets the next run */
    /* A missing workspace would otherwise be recorded as a permanent tool error. */
    if (stat(workspace, &st) != 0 || !S_ISDIR(st.st_mode)) {
        fprintf(stderr, "pic: workspace is not a directory: %s\n", workspace);
        return 1;
    }
    if (i < argc && (strcmp(argv[i], "trust") == 0 || strcmp(argv[i], "share") == 0 || strcmp(argv[i], "scoped-models") == 0 || strcmp(argv[i], "bug") == 0 ||
                       strcmp(argv[i], "prompts") == 0 || strcmp(argv[i], "skills") == 0 || strcmp(argv[i], "login") == 0 ||
                       strcmp(argv[i], "logout") == 0 || strcmp(argv[i], "keys") == 0 || strcmp(argv[i], "auth") == 0)) {
        return user_command(argc - i, argv + i, workspace);
    }
    if (no_session) {
        if (nosession_db(db_path, sizeof db_path) != 0) {
            fputs("pic: cannot make a temporary journal for --no-session\n", stderr);
            return 1;
        }
        db = db_path;
        (void)setenv("PIC_PI_EXPORT", "0", 1); /* nothing of it reaches ctx either */
    }
    acp_db_explicit = db != NULL && !no_session;
    if (!db && !acp_mode) {
        if (default_db(workspace, db_path, sizeof db_path) != 0) {
            fprintf(stderr, "pic: cannot create %s/.pic\n", workspace);
            return 1;
        }
        db = db_path;
    }
    /* Opened as a journal, the user database would gain a journal's tables and be registered as
     * the workspace's journal. */
    if (db && pic_userdb_is(db)) {
        fprintf(stderr, "pic: %s is pic's user database, not a journal; --db names a workspace's journal "
                        "(WORKSPACE/.pic/journal.sqlite)\n", db);
        return 1;
    }
    /* Another process's conversation: the narrow open, no lease, no hooks. */
    if (i < argc && strcmp(argv[i], "send") == 0) {
        return send_message_command(argv[0], db, workspace, argc - i - 1, argv + i + 1);
    }
    if (i < argc && strcmp(argv[i], "answer") == 0) {
        return answer_command(db, argc - i - 1, argv + i + 1);
    }
    if (i < argc && (strcmp(argv[i], "loop") == 0 || strcmp(argv[i], "monitor") == 0 || strcmp(argv[i], "goal") == 0)) {
        return loop_command(db, workspace, model, argv[i], argc - i - 1, argv + i + 1);
    }
    if (i < argc && (strcmp(argv[i], "remote-control") == 0 || strcmp(argv[i], "rc") == 0)) {
        return remote_command(argv[0], db, workspace, argc - i - 1, argv + i + 1);
    }
    if (i < argc && strcmp(argv[i], "doctor") == 0 && (argc - i == 1 || (argc - i == 2 && strcmp(argv[i + 1], "--json") == 0))) {
        return pic_doctor(db, json_events || argc - i == 2);
    }
    if (i < argc && strcmp(argv[i], "update") == 0) {
        char me[PATH_MAX];
        const pic_platform *pf = pic_platform_get();
        if (!pf->self_path || pf->self_path(me, sizeof me) != 0) {
            (void)snprintf(me, sizeof me, "%s", "");
        }
        return pic_update_main(me, argc - i - 1, argv + i + 1);
    }
    if (i < argc && strcmp(argv[i], "attach") == 0) {
        pic_store_role("pic attach", 1); /* a follower: it ends when a newer pic waits to migrate */
        return attach_command(argv[0], db, workspace, thinking_opt, model, argc - i - 1, argv + i + 1);
    }
    if (i < argc && strcmp(argv[i], "hooks") == 0 && argc - i == 1) {
        return pic_hooks_list(workspace, stdout) == 0 ? 0 : 1;
    }
    hooks = pic_hooks_load(workspace, main_hook_owner[0] ? main_hook_owner : NULL, stderr);
    verify_command = pic_verify_load(workspace, stderr);
    if (i < argc && strcmp(argv[i], "hooks") == 0 && argc - i == 3 && strcmp(argv[i + 1], "end") == 0 && !hooks) {
        return 0; /* nothing configured: nothing to end */
    }
    if (i + 1 < argc && strcmp(argv[i], "mcp") == 0 && strcmp(argv[i + 1], "serve") == 0) {
        if (i + 2 != argc) {
            fputs("pic: pic mcp serve takes no arguments\n", stderr);
            return 2;
        }
        for (int k = 1; k < i; k++) { /* refuse what it would ignore, --permission-mode and --model among them */
            int value = strcmp(argv[k], "--db") == 0 || strcmp(argv[k], "--workspace") == 0 ||
                        strcmp(argv[k], "--exec-timeout") == 0 || tool_option(argv[k]);
            if (value) {
                k++;
            } else if (tool_switch(argv[k]) != 1 && tool_switch(argv[k]) != 2) {
                fprintf(stderr, "pic: pic mcp serve does not take %s: it serves pic's own tools, chosen with --tools,"
                                " --exclude-tools, --no-tools and --no-builtin-tools, in --workspace\n",
                        argv[k]);
                return 2;
            }
        }
        return pic_mcp_serve(workspace, exec_seconds); /* pic's own tools to an MCP client (mcp_serve.c) */
    }
    if (acp_mode) {
        pic_acp_serve_opts ao;
        memset(&ao, 0, sizeof ao);
        ao.workspace = workspace;
        ao.db_path = db;
        ao.db_explicit = acp_db_explicit;
        ao.model = model;
        ao.thinking = thinking_opt;
        ao.permission_mode = permission_opt;
        ao.provider_script = acp_provider_script;
        ao.provider_url = acp_provider_url;
        ao.exec_seconds = exec_seconds;
        ao.max_requests = bench.max_requests;
        ao.context_window = context_window;
        ao.system_replace = system_replace;
        ao.system_append = system_append;
        ao.system_nappend = system_nappend;
        ao.open_store = open_store;
        ao.default_db = default_db;
        ao.make_provider = acp_make_provider;
        ao.provider_for = provider_for;
        rc = pic_acp_serve(&ao);
        pic_hooks_free(hooks);
        free(verify_command);
        return rc;
    }
    static char forked_id[64];
    if (rpc_mode) {
        pic_rpc_host h;
        if (fork_opt) {
            if (do_fork_opt(db, fork_opt, name_opt, forked_id, sizeof forked_id) != 0) {
                pic_hooks_free(hooks);
                free(verify_command);
                return 1;
            }
            rpc_session = forked_id;
        }
        memset(&h, 0, sizeof h);
        quiet = 1; /* conversations end when the process does */
        rpc_workspace = workspace;
        rpc_exec_seconds = exec_seconds;
        h.db = db;
        h.workspace = workspace;
        h.exec_seconds = exec_seconds;
        h.model_named = model_flag != NULL;
        h.session_name = name_opt;
        h.open = open_store;
        h.prompt = rpc_prompt;
        h.provider = rpc_provider;
        h.key_ready = rpc_key_ready;
        h.level = rpc_level;
        h.expand = expand_template;
        h.end = end_conversations;
        h.commands = rpc_commands;
        h.ncommands = sizeof rpc_commands / sizeof rpc_commands[0];
        pic_store_role("pic --mode rpc", 0);
        rc = pic_rpc_main(&h, model, rpc_session);
        pic_events_init(&events, stdout, stderr, 1, 0);
        pic_events_set_active(&events);
        pic_subagent_shutdown();
        pic_events_set_active(NULL);
        pic_hooks_free(hooks);
        free(verify_command);
        return rc;
    }
    if (i >= argc || strcmp(argv[i], "tui") == 0) {
        char self[PATH_MAX];
        pic_tui_options t;
        const char *resume = NULL, *new_id = NULL;
        memset(&t, 0, sizeof t);
        if (i < argc) {
            for (int j = i + 1; j < argc;) {
                if (strcmp(argv[j], "-c") == 0) {
                    if (fork_opt) {
                        fputs("pic: --fork cannot be combined with -c\n", stderr);
                        pic_hooks_free(hooks);
                        free(verify_command);
                        return 2;
                    }
                    resume = "latest";
                    j++;
                } else if (strcmp(argv[j], "--session") == 0 && j + 1 < argc) {
                    if (fork_opt) {
                        fputs("pic: --fork cannot be combined with --session\n", stderr);
                        pic_hooks_free(hooks);
                        free(verify_command);
                        return 2;
                    }
                    resume = argv[j + 1];
                    j += 2;
                } else if (strcmp(argv[j], "--harness") == 0 && j + 1 < argc) {
                    if (!argv[j + 1][0]) {
                        fputs("pic: --harness requires a harness name\n", stderr);
                        pic_hooks_free(hooks);
                        free(verify_command);
                        return 2;
                    }
                    harness_opt = argv[j + 1];
                    j += 2;
                } else if (strcmp(argv[j], "--portal") == 0 && j + 1 < argc) {
                    if (!argv[j + 1][0]) {
                        fputs("pic: --portal requires a portal id\n", stderr);
                        pic_hooks_free(hooks);
                        free(verify_command);
                        return 2;
                    }
                    portal_opt = argv[j + 1];
                    j += 2;
                } else {
                    pic_hooks_free(hooks);
                    free(verify_command);
                    return usage();
                }
            }
        }
        if (harness_opt && portal_opt) {
            fputs("pic: --harness and --portal cannot be combined\n", stderr);
            pic_hooks_free(hooks);
            free(verify_command);
            return 2;
        }
        if ((harness_opt || portal_opt) && !(isatty(STDIN_FILENO) && isatty(STDOUT_FILENO))) {
            fprintf(stderr, "pic: %s requires a terminal\n", harness_opt ? "--harness" : "--portal");
            pic_hooks_free(hooks);
            free(verify_command);
            return 2;
        }
        if (!resume && fork_opt) {
            if (do_fork_opt(db, fork_opt, name_opt, forked_id, sizeof forked_id) != 0) {
                pic_hooks_free(hooks);
                free(verify_command);
                return 1;
            }
            resume = forked_id;
        } else if (!resume && rpc_session) { /* pic -c, pic --session ID */
            resume = rpc_session;
        }
        if (session_id) { /* Pi: that conversation, else a new one that takes the id */
            pic_store probe;
            int exists = 0;
            if (open_store(&probe, db) == 0) {
                exists = session_id_exists(&probe, session_id);
            }
            pic_close(&probe);
            if (exists) {
                resume = session_id;
            } else {
                new_id = session_id;
            }
        }
        self_path(argv[0], self, sizeof self);
        t.self = self;
        t.db = db;
        t.workspace = workspace;
        t.model = model;
        t.default_model = default_saved;
        t.exec_seconds = exec_seconds;
        t.context_window = context_window;
        t.resume = resume;
        t.new_id = new_id;
        t.pick = resume_pick;
        t.tui_mode = tui_mode;
        t.theme = theme;
        t.system_replace = system_replace;
        t.system_append = system_append;
        t.system_nappend = system_nappend;
        t.tools = tools_opt;
        t.exclude_tools = exclude_opt;
        t.no_tools = no_tools_opt;
        t.no_builtin_tools = no_builtin_opt;
        t.no_mcp = no_mcp_opt;
        t.mcp_configs = pic_mcp_config_texts(&t.mcp_nconfigs);
        t.strict_mcp = strict_mcp_opt;
        t.permission_mode = permission_opt;
        t.key = key_opt;
        t.offline = pic_offline_forced();
        t.trust_override = trust_opt;
        t.no_skills = no_skills_opt;
        t.no_prompt_templates = no_prompts_opt;
        t.no_context_files = no_context_opt;
        t.no_themes = no_themes_opt;
        t.skills = skill_opt;
        t.nskills = skill_n;
        t.prompt_templates = prompt_opt;
        t.nprompt_templates = prompt_n;
        t.scoped_models = models_opt;
        t.nscoped_models = models_n;
        t.name = name_opt;
        t.harness = harness_opt;
        t.portal = portal_opt;
        t.verbose = verbose_opt;
        t.model_named = model_flag != NULL;
        tui_host.db = db;
        tui_host.workspace = workspace;
        tui_host.exec_seconds = exec_seconds;
        tui_host.open = open_store;
        tui_host.commands = rpc_commands;
        tui_host.ncommands = sizeof rpc_commands / sizeof rpc_commands[0];
        t.ask = tui_ask;
        t.event_fd = pic_subagent_event_fd;
        t.drain_events = pic_subagent_event_drain_cb;
        t.shutdown_subagents = pic_subagent_shutdown;
        { /* the line under the banner: no key yet, or why this model */
            static char note[512];
            char name[256];
            if (!harness_opt && !portal_opt) {
                if (!model_with_key(model, name, sizeof name)) {
                    (void)snprintf(note, sizeof note,
                                   "No key yet: /login, or export a provider key such as OPENROUTER_API_KEY.");
                } else if (strcmp(model_why, "from --model") != 0) {
                    (void)snprintf(note, sizeof note, "model %s (%s; /model to change)", name, model_why);
                }
            }
            t.model_note = note[0] ? note : NULL;
        }
        {
            int tui_rc = pic_tui_main(&t);
            pic_subagent_shutdown();
            return tui_rc;
        }
    }
    if (strcmp(argv[i], "chat") == 0 && argc - i == 1) {
        return repl(db, workspace, model, exec_seconds, NULL);
    }
    if (strcmp(argv[i], "chat") == 0 && argc - i == 2 && strcmp(argv[i + 1], "-c") == 0) {
        return repl(db, workspace, model, exec_seconds, "latest");
    }
    if (strcmp(argv[i], "chat") == 0 && argc - i == 3 && strcmp(argv[i + 1], "--session") == 0) {
        return repl(db, workspace, model, exec_seconds, argv[i + 2]);
    }
    {
        char role[48];
        (void)snprintf(role, sizeof role, "pic %s", print_mode ? "-p" : argv[i]);
        pic_store_role(role, 0);
    }
    if (open_store(&s, db) != 0) {
        fprintf(stderr, "pic: %s\n", s.err);
        pic_close(&s);
        return 1;
    }
    {
        char real[PATH_MAX];
        const char *ws = realpath(workspace, real) ? real : workspace;
        if (!strstr(db, NOSESSION_MARK)) {
            (void)pic_workspace_touch(ws, db);
        }
        pic_proc_scope(ws, NULL);
    }
    if (print_mode) {
        if (session_id && !rpc_session) { /* Pi: the conversation with this id, else a new one under it */
            if (session_id_exists(&s, session_id)) {
                rpc_session = session_id;
            } else {
                fprintf(stderr, "pic: no conversation with id '%s'; creating a new one with that id\n", session_id);
                ask_new_id = session_id;
            }
        }
        rc = print_command(&s, workspace, model, exec_seconds, fork_opt, rpc_session);
        if (rc == 125) { /* the message is out already */
            pic_close(&s);
            return 1;
        }
    } else if (strcmp(argv[i], "ask") == 0) {
        rc = ask_command(&s, workspace, model, exec_seconds, fork_opt, argc - i - 1, argv + i + 1);
        if (rc == 2) {
            pic_close(&s);
            return usage();
        }
        if (rc == 126) { /* said already, usage error */
            pic_close(&s);
            return 2;
        }
        if (rc == 125) { /* said already */
            pic_close(&s);
            return 1;
        }
    } else if (strcmp(argv[i], "submit") == 0 && submit_args(argc - i, argv + i)) {
        int duplicate = 0, fresh = 0, a = argc - i;
        int64_t first = 0;
        char joined[64], sid[64] = "", *images_json = NULL, *text = NULL;
        const char *images_from = a >= 5 && strcmp(argv[argc - 2], "--images") == 0 ? argv[argc - 1] : NULL;
        const char *session = a >= 5 && strcmp(argv[i + 3], "--session") == 0 ? argv[i + 4] : NULL;
        pic_image *images = NULL;
        unsigned char *bytes = NULL;
        size_t nimages = 0, ilen = 0;
        const char *error = NULL;
        if (a >= 5 && strcmp(argv[i + 3], "--new-session") == 0) { /* a new conversation with that id (pic remote's) */
            if (!valid_session_id(argv[i + 4])) {
                fprintf(stderr, "pic: --new-session: not a conversation id: %s\n", argv[i + 4]);
                pic_close(&s);
                return 2;
            }
            ask_new_id = argv[i + 4];
        }
        /* with --model, the request records its model and level, as ask's does (pic remote's prompts);
         * preflight its credential before admitting anything into the journal */
        rc = 0;
        if (model_flag) {
            pic_model m;
            if (pic_model_resolve(model_flag, &m, s.err, sizeof s.err) != 0 ||
                pic_cred_preflight(m.provider, m.key_env, m.key_literal, model_flag, key_opt, s.err, sizeof s.err) != 0) {
                rc = -1;
            }
        }
        s.model = model_flag;
        s.thinking = model_flag ? thinking_opt : NULL;
        /* --images: Pi's image content as a JSON array, from FILE or stdin (pic remote's) */
        if (rc == 0 && images_from && !(images_json = strcmp(images_from, "-") == 0 ? read_piped_stdin()
                                                                                    : pic_input_read(images_from, 64u << 20, 0, &ilen, NULL))) {
            fprintf(stderr, "pic: --images: cannot read %s\n", images_from);
            pic_close(&s);
            return 1;
        }
        pic_image_prep prep = {pic_settings_bool("images.autoResize"), pic_settings_bool("images.blockImages"), NULL, 0};
        if (rc != 0) {
            /* preflight failed */
        } else if (images_json && pic_images_from_json(s.db, images_json, "$", 1, &images, &nimages, &bytes, &error) != 0) {
            (void)snprintf(s.err, sizeof s.err, "--images: %s", error ? error : "not an array of image content");
            rc = -1;
        } else if (!(text = pic_image_prepare_ex(argv[i + 2], images, &nimages, &prep, s.err, sizeof s.err))) {
            rc = -1; /* images that cannot go inline become notes after the text, as Pi's */
        } else {
            rc = s.hooks && hook_conversation(&s, session, sid, &fresh, text, &first) != 0
                     ? -1
                     : pic_submit_hooked(&s, argv[i + 1], text, images, nimages, fresh ? NULL : sid[0] ? sid : session,
                                         fresh ? sid : !session ? ask_new_id : NULL, first, &duplicate, joined, sizeof joined);
        }
        s.model = s.thinking = NULL;
        if (rc == 0) {
            puts(duplicate ? "duplicate: already admitted" : "admitted");
        }
        pic_image_prep_free(&prep);
        free(text);
        free(images);
        free(bytes);
        free(images_json);
        end_own(&s, sid);
    } else if (strcmp(argv[i], "compact") == 0 && argc - i >= 2 && argc - i <= 4 && strcmp(argv[i + 1], "--now") == 0) {
        /* Pi's /compact: at once, with this model (its events with --json). */
        pic_provider provider;
        sqlite3_int64 seq = 0;
        memset(&provider, 0, sizeof provider);
        rc = model_provider(&provider, model, NULL, workspace, s.err, sizeof s.err);
        if (rc == 0) {
            pic_model m;
            if (pic_model_resolve(built_model, &m, s.err, sizeof s.err) != 0 ||
                pic_cred_ready(m.provider, m.key_env, m.key_literal, s.err, sizeof s.err) != 0) {
                rc = -1;
            }
        }
        if (rc == 0) {
            if (context_window >= 0) {
                provider.context_window = context_window;
            }
            if (json_events) {
                pic_events_init(&events, stdout, stderr, 1, 0);
                s.events = &events;
            }
            catch_interrupt();
            rc = pic_compact_now(&s, &provider, argc - i >= 3 ? argv[i + 2] : "latest", argc - i == 4 ? argv[i + 3] : NULL,
                                 &seq);
            s.events = NULL;
        }
        if (provider.free) {
            provider.free(&provider);
        }
        if (rc == 0 && !json_events) {
            sqlite3_stmt *q = NULL;
            if (sqlite3_prepare_v2(s.db, "SELECT coalesce(tokens_before, 0) FROM pic_entry WHERE seq = ?", -1, &q, NULL) ==
                SQLITE_OK) {
                sqlite3_bind_int64(q, 1, seq);
                if (sqlite3_step(q) == SQLITE_ROW) {
                    printf("compacted %lld tokens of history into a summary\n", (long long)sqlite3_column_int64(q, 0));
                }
            }
            sqlite3_finalize(q);
        }
    } else if (strcmp(argv[i], "compact") == 0 && argc - i <= 3) {
        char id[64];
        rc = pic_compact_request(&s, argc - i >= 2 ? argv[i + 1] : "latest", argc - i == 3 ? argv[i + 2] : NULL, id,
                                 sizeof id);
        if (rc == 0) {
            printf("%s will be compacted before its next request\n", id);
        }
    } else if (strcmp(argv[i], "export") == 0 && argc - i >= 3 && argc - i <= 4 && strcmp(argv[i + 1], "--html") == 0) {
        const char *path = argc - i == 4 ? argv[i + 3] : "-";
        FILE *f = strcmp(path, "-") == 0 ? stdout : fopen(path, "w");
        if (!f) {
            (void)snprintf(s.err, sizeof s.err, "cannot write %s: %s", path, strerror(errno));
            rc = -1;
        } else {
            rc = pic_export_html(&s, argv[i + 2], f);
            if (f != stdout && fclose(f) != 0 && rc == 0) {
                (void)snprintf(s.err, sizeof s.err, "cannot write %s: %s", path, strerror(errno));
                rc = -1;
            }
        }
    } else if (strcmp(argv[i], "tree") == 0 && argc - i >= 2 && argc - i <= 4 && strcmp(argv[i + 1], "--json") == 0) {
        if (argc - i >= 3 && strcmp(argv[i + 2], "--all") == 0) {
            rc = pic_tree_all_json(&s, argc - i == 4 ? argv[i + 3] : "latest", stdout);
        } else if (argc - i <= 3) {
            rc = pic_tree_json(&s, argc - i == 3 ? argv[i + 2] : "latest", stdout);
        } else {
            pic_close(&s);
            return usage();
        }
    } else if (claude_path) {
        pic_claude_import made_by;
        char made[64];
        FILE *f = fopen(claude_path, "r");
        if (!f) {
            (void)snprintf(s.err, sizeof s.err, "cannot read %s: %s", claude_path, strerror(errno));
            rc = -1;
        } else {
            rc = pic_import_claude(&s, f, claude_until, made, sizeof made, &made_by);
            fclose(f);
        }
        if (rc == 0) {
            printf("%s\nrequests %ld, tool calls %ld structured, %ld as text\n"
                   "context %ld tokens (pic estimate: chars/4 of the messages)\n",
                   made, made_by.requests, made_by.calls, made_by.text_calls, made_by.context_tokens);
            if (made_by.usage >= 0) {
                printf("transcript usage %lld tokens (input + cache read + cache write of the last reply)\n", made_by.usage);
            } else {
                puts("transcript usage none recorded");
            }
        }
        /* --count: the first request pic would send, its system prompt and
         * tools frozen as that request freezes them, by the provider's counter. */
        if (rc == 0 && claude_count) {
            pic_provider provider;
            long counted = 0;
            if (pic_begin(&s) != 0) {
                rc = -1;
            } else if ((pic_toolset_model(model), pic_sync_session(&s, workspace, 0, made_by.last)) != 0 || pic_commit(&s) != 0) {
                pic_rollback(&s);
                rc = -1;
            } else if (model_provider(&provider, model, claude_url, workspace, s.err, sizeof s.err) != 0) {
                rc = -1;
            } else {
                if (!provider.count) {
                    printf("counted: %.*s has no token-counting endpoint; the estimate stands\n",
                           (int)strcspn(provider.model, "/"), provider.model);
                } else {
                    s.err[0] = '\0';
                    rc = provider.count(&provider, &s, made_by.last, &counted, s.err, sizeof s.err);
                    if (rc == 0) {
                        printf("counted %ld tokens (anthropic count_tokens: system prompt, tools and messages)\n", counted);
                    }
                }
                provider.free(&provider);
            }
        }
    } else if (strcmp(argv[i], "import") == 0 && argc - i == 2) {
        char made[64];
        long turns = 0;
        FILE *f = strcmp(argv[i + 1], "-") == 0 ? stdin : fopen(argv[i + 1], "r");
        if (!f) {
            (void)snprintf(s.err, sizeof s.err, "cannot read %s: %s", argv[i + 1], strerror(errno));
            rc = -1;
        } else {
            rc = pic_import_pi(&s, f, made, sizeof made, &turns);
            if (f != stdin) {
                fclose(f);
            }
            if (rc == 0) {
                printf("%s\n", made);
            }
        }
    } else if (strcmp(argv[i], "export") == 0 && argc - i <= 3 && argc - i >= 2 && strcmp(argv[i + 1], "--pi") == 0) {
        rc = pic_export_pi(&s, workspace, argc - i == 3 ? argv[i + 2] : NULL, NULL);
    } else if (strcmp(argv[i], "export") == 0 && (argc - i == 1 || (argc - i == 3 && strcmp(argv[i + 1], "--since") == 0))) {
        char real[PATH_MAX];
        rc = pic_export(&s, realpath(workspace, real) ? real : workspace, argc - i == 3 ? strtoll(argv[i + 2], NULL, 10) : 0,
                        stdout);
    } else if (strcmp(argv[i], "sessions") == 0 && argc - i >= 3 && strcmp(argv[i + 1], "delete") == 0) {
        for (int j = i + 2; j < argc; j++) { /* each on its own: one that cannot be deleted leaves the rest */
            char id[64], title[160];
            if (pic_trash_delete(&s, argv[j], id, sizeof id, title, sizeof title) == 0) {
                printf("deleted %s  %s  (pic sessions restore %s brings it back)\n", id, *title ? title : "-", id);
            } else {
                fprintf(stderr, "pic: %s\n", s.err);
                rc = 1;
            }
        }
        s.err[0] = '\0';
        if (rc != 0) {
            pic_close(&s);
            return 1;
        }
    } else if (strcmp(argv[i], "sessions") == 0 && argc - i <= 3 && argc - i >= 2 && strcmp(argv[i + 1], "restore") == 0) {
        char id[64], title[160];
        rc = pic_trash_restore(&s, argc - i == 3 ? argv[i + 2] : NULL, id, sizeof id, title, sizeof title);
        if (rc == 0) {
            printf("restored %s  %s\n", id, *title ? title : "-");
        }
    } else if (strcmp(argv[i], "sessions") == 0 && argc - i >= 2 && argc - i <= 3 && strcmp(argv[i + 1], "trash") == 0 &&
               (argc - i == 2 || strcmp(argv[i + 2], "--json") == 0)) {
        rc = pic_trash_list(&s, argc - i == 3, stdout);
    } else if (strcmp(argv[i], "sessions") == 0 && argc - i == 2 && strcmp(argv[i + 1], "empty-trash") == 0) {
        long long count = 0, n = 0, bytes = 0;
        rc = pic_trash_purge(&s, LLONG_MAX, &count);
        if (rc == 0) { /* what they alone held goes now too */
            (void)pic_prune(&s, 0, &n, &bytes);
            s.err[0] = '\0';
            printf("purged %lld conversation%s for good\n", count, count == 1 ? "" : "s");
        }
    } else if (strcmp(argv[i], "sessions") == 0 && argc - i == 2 && strcmp(argv[i + 1], "--json") == 0) {
        rc = pic_sessions_json(&s, 0, stdout);
    } else if (strcmp(argv[i], "sessions") == 0 && argc - i == 3 && strcmp(argv[i + 1], "prompts") == 0 &&
               strcmp(argv[i + 2], "--json") == 0) {
        rc = pic_prompts_json(&s, stdout);
    } else if (strcmp(argv[i], "sessions") == 0 && argc - i >= 2 && argc - i <= 3 && strcmp(argv[i + 1], "archived") == 0 &&
               (argc - i == 2 || strcmp(argv[i + 2], "--json") == 0)) {
        rc = argc - i == 3 ? pic_sessions_json(&s, 1, stdout) : pic_sessions(&s, 1, stdout);
    } else if ((strcmp(argv[i], "archive") == 0 || strcmp(argv[i], "unarchive") == 0) && argc - i >= 2) {
        int on = strcmp(argv[i], "archive") == 0;
        for (int j = i + 1; j < argc; j++) { /* each on its own: one not found leaves the rest */
            char id[64], title[160];
            long long ms;
            if (pic_archive_set(&s, argv[j], on, id, sizeof id, title, sizeof title, &ms) == 0) {
                if (on) {
                    printf("archived %s  %s  (pic unarchive %s brings it back)\n", id, *title ? title : "-", id);
                } else {
                    printf("unarchived %s  %s\n", id, *title ? title : "-");
                }
            } else {
                fprintf(stderr, "pic: %s\n", s.err);
                rc = 1;
            }
        }
        s.err[0] = '\0';
        if (rc != 0) {
            pic_close(&s);
            return 1;
        }
    } else if (strcmp(argv[i], "log") == 0 && argc - i >= 2 && argc - i <= 3 && strcmp(argv[i + 1], "--json") == 0) {
        rc = pic_session_log_json(&s, argc - i == 3 ? argv[i + 2] : "latest", stdout);
    } else if (strcmp(argv[i], "sessions") == 0 && argc - i == 1) {
        rc = pic_sessions(&s, 0, stdout);
    } else if (strcmp(argv[i], "sessions") == 0 && argc - i >= 2 && argc - i <= 3 && strcmp(argv[i + 1], "--all") == 0 &&
               (argc - i == 2 || strcmp(argv[i + 2], "--json") == 0)) {
        /* every workspace's: what send_message can reach */
        rc = pic_peer_sessions_all(stdout, argc - i == 3, s.err, sizeof s.err);
    } else if (strcmp(argv[i], "log") == 0 && argc - i <= 2) {
        rc = pic_session_log(&s, argc - i == 2 ? argv[i + 1] : "latest", stdout);
    } else if (strcmp(argv[i], "name") == 0 && argc - i == 3) {
        rc = pic_session_name(&s, argv[i + 1], argv[i + 2]);
    } else if (strcmp(argv[i], "fork") == 0 && argc - i >= 5 && strcmp(argv[i + 2], "--at") == 0 &&
               strcmp(argv[i + 4], "--summarize") == 0) {
        /* Pi's /tree with a summary of the branch left behind: its request
         * goes to the model, or to --script / --api-url as pic run's would. */
        const char *instructions = NULL, *script = NULL, *url = NULL;
        pic_provider provider;
        char made[64];
        memset(&provider, 0, sizeof provider);
        for (int j = i + 5; j < argc; j += 2) {
            if (j + 1 >= argc) {
                pic_close(&s);
                return usage();
            }
            if (strcmp(argv[j], "--instructions") == 0) {
                instructions = argv[j + 1];
            } else if (strcmp(argv[j], "--script") == 0) {
                script = argv[j + 1];
            } else if (strcmp(argv[j], "--api-url") == 0) {
                url = argv[j + 1];
            } else {
                pic_close(&s);
                return usage();
            }
        }
        rc = script ? pic_provider_script(&provider, script) : model_provider(&provider, model, url, workspace, s.err, sizeof s.err);
        if (rc == 0) {
            if (context_window >= 0) {
                provider.context_window = context_window;
            }
            catch_interrupt();
            rc = pic_branch_summarize(&s, &provider, argv[i + 1], strtoll(argv[i + 3], NULL, 10), instructions, made, sizeof made);
            if (rc == 0) {
                puts(made);
            }
        }
        if (provider.free) {
            provider.free(&provider);
        }
    } else if (strcmp(argv[i], "fork") == 0 && (argc - i == 2 || (argc - i == 4 && strcmp(argv[i + 2], "--at") == 0))) {
        char made[64];
        rc = pic_fork(&s, argv[i + 1], argc - i == 4 ? strtoll(argv[i + 3], NULL, 10) : 0, made, sizeof made);
        if (rc == 0) {
            puts(made);
        }
    } else if (strcmp(argv[i], "rewind") == 0) {
        rc = rewind_command(&s, workspace, argc - i - 1, argv + i + 1);
        if (rc == 2 || rc == 3) {
            pic_close(&s);
            return rc == 2 ? usage() : 3;
        }
    } else if (strcmp(argv[i], "bash") == 0) {
        int status = 0;
        rc = bash_command(&s, workspace, exec_seconds, argc - i - 1, argv + i + 1, &status);
        if (rc == 0) {
            pic_close(&s);
            return json_events ? 0 : status;
        }
    } else if (strcmp(argv[i], "cancel") == 0 && argc - i == 2) {
        rc = pic_cancel(&s, argv[i + 1]);
        if (rc == 0) {
            puts("cancelled");
        }
    } else if (strcmp(argv[i], "run") == 0) {
        const char *provider_name = NULL, *script = NULL, *url = NULL, *only = NULL;
        int run_model_given = model_flag != NULL;
        pic_provider provider;
        memset(&provider, 0, sizeof provider);
        for (int j = i + 1; j < argc; j += 2) {
            if (j + 1 >= argc) {
                pic_close(&s);
                return usage();
            }
            if (strcmp(argv[j], "--session") == 0) {
                only = argv[j + 1];
            } else if (strcmp(argv[j], "--script") == 0) {
                script = argv[j + 1];
            } else if (strcmp(argv[j], "--provider") == 0) {
                provider_name = argv[j + 1];
            } else if (strcmp(argv[j], "--model") == 0) {
                model = argv[j + 1];
                run_model_given = 1;
            } else if (strcmp(argv[j], "--api-url") == 0) {
                url = argv[j + 1];
            } else {
                pic_close(&s);
                return usage();
            }
        }
        if (script && provider_name) {
            pic_close(&s);
            return usage();
        } else if (script) {
            rc = pic_provider_script(&provider, script);
        } else if (!script) {
            rc = model_provider(&provider, model, url, workspace, s.err, sizeof s.err);
            s.provider_for = provider_for; /* each request finishes with its own model */
        } else {
            pic_close(&s);
            return usage();
        }
        if (rc == 0 && only) { /* only that conversation's requests, its unfinished one first */
            char sid[64], target[200] = "";
            sqlite3_stmt *q = NULL;
            rc = pic_session_resolve(&s, only, sid, sizeof sid);
            if (rc == 0 && sqlite3_prepare_v2(s.db, "SELECT coalesce(min(id), 0) FROM pic_submission WHERE session_id = ?"
                                                    " AND status = 'admitted'", -1, &q, NULL) == SQLITE_OK) {
                sqlite3_bind_text(q, 1, sid, -1, SQLITE_STATIC);
                if (sqlite3_step(q) == SQLITE_ROW) {
                    s.running = sqlite3_column_int64(q, 0);
                }
                sqlite3_finalize(q);
                q = NULL;
            }
            if (rc == 0 && !script && !s.running) { /* preflight before waking a pending inbox message */
                char own[200] = "", level[16] = "", label[PIC_CRED_LABEL_CAP] = "";
                pic_model m;
                if (!run_model_given &&
                    pic_session_choice(&s, sid, own, sizeof own, level, sizeof level, label, sizeof label) == 1) {
                    (void)snprintf(target, sizeof target, "%s", own);
                }
                if (!target[0]) {
                    (void)snprintf(target, sizeof target, "%s", built_model);
                }
                if (pic_model_resolve(target, &m, s.err, sizeof s.err) != 0) {
                    rc = -1;
                } else {
                    if (!key_opt && label[0]) {
                        (void)pic_cred_override(m.provider, label);
                    }
                    pic_cred_model(target);
                    if (pic_cred_ready(m.provider, m.key_env, m.key_literal, s.err, sizeof s.err) != 0) {
                        if (!key_opt && label[0]) {
                            (void)pic_cred_override(m.provider, NULL);
                        }
                        rc = -1;
                    }
                }
            }
            s.session_only = 1;
            if (rc == 0 && !s.running) { /* a prompt waiting in its inbox: a wake (docs/design/grapevine.md) */
                char *mw = pic_setting("grapevine.maxWakes");
                int woke = pic_inbox_wake(&s, sid, mw ? strtol(mw, NULL, 10) : 0);
                free(mw);
                if (woke < 0) {
                    rc = -1;
                } else if (woke == 0) {
                    (void)snprintf(s.err, sizeof s.err, "conversation %s has no unfinished request", sid);
                    rc = -1;
                }
            }
        } else if (rc == 0 && !script) {
            int needs_default = 0;
            sqlite3_stmt *q = NULL;
            if (sqlite3_prepare_v2(s.db, "SELECT EXISTS (SELECT 1 FROM pic_submission WHERE status = 'admitted'"
                                         " AND coalesce(model, '') = '')",
                                   -1, &q, NULL) == SQLITE_OK) {
                if (sqlite3_step(q) == SQLITE_ROW) {
                    needs_default = sqlite3_column_int(q, 0);
                }
            }
            sqlite3_finalize(q);
            if (needs_default) {
                pic_model m;
                if (pic_model_resolve(built_model, &m, s.err, sizeof s.err) != 0 ||
                    pic_cred_ready(m.provider, m.key_env, m.key_literal, s.err, sizeof s.err) != 0) {
                    rc = -1;
                }
            }
        }
        if (rc == 0) {
            pic_events *prev_ev = pic_events_get_active();
            if (context_window >= 0) {
                provider.context_window = context_window;
            }
            if (json_events || force_stream) {
                pic_events_init(&events, stdout, stderr, json_events, !json_events);
                s.events = &events;
                if (json_events) {
                    pic_events_set_active(&events);
                }
            }
            catch_interrupt();
            rc = run_with_commands(&s, workspace, &provider, exec_seconds);
            if (json_events) {
                if (pic_push_ready && pic_push_fd >= 0) {
                    pic_push_ready();
                }
                pic_events_set_active(prev_ev);
            }
        }
        if (provider.free) {
            provider.free(&provider);
        }
    } else if (strcmp(argv[i], "hooks") == 0 && argc - i == 3 && strcmp(argv[i + 1], "end") == 0) {
        rc = pic_hooks_end_owned(&s, argv[i + 2]); /* the terminal, on exit: PIC_HOOK_OWNER names it */
    } else if (strcmp(argv[i], "dump") == 0 && argc - i == 1) {
        rc = pic_dump(&s);
    } else if (strcmp(argv[i], "usage") == 0 && argc - i >= 2 && strcmp(argv[i + 1], "--by-trial") == 0 &&
               (argc - i == 2 || (argc - i == 3 && strcmp(argv[i + 2], "--json") == 0))) {
        rc = pic_usage_by_trial(&s, argc - i == 3, stdout);
    } else if (strcmp(argv[i], "usage") == 0 && argc - i >= 2 && strcmp(argv[i + 1], "--by-wake") == 0 &&
               (argc - i == 2 || (argc - i == 3 && strcmp(argv[i + 2], "--json") == 0))) {
        rc = pic_usage_by_wake(&s, argc - i == 3, stdout);
    } else if (strcmp(argv[i], "usage") == 0 && argc - i >= 2 && strcmp(argv[i + 1], "--by-tool") == 0 &&
               (argc - i == 2 || (argc - i == 3 && strcmp(argv[i + 2], "--json") == 0))) {
        rc = pic_usage_by_tool(&s, argc - i == 3, stdout);
    } else if (strcmp(argv[i], "usage") == 0 && argc - i >= 2 && strcmp(argv[i + 1], "--lapse") == 0 &&
               (argc - i == 2 || (argc - i == 3 && strcmp(argv[i + 2], "--json") == 0))) {
        rc = pic_lapse_report(s.db, argc - i == 3, stdout);
    } else if (strcmp(argv[i], "result") == 0 && argc - i == 2) {
        rc = print_result(&s, argv[i + 1]);
    } else if (strcmp(argv[i], "check") == 0 && argc - i == 1) {
        rc = pic_check_deep(&s);
        if (rc == 0) {
            puts("check: ok");
        }
    } else if (strcmp(argv[i], "prune") == 0 && (argc - i == 1 || (argc - i == 2 && strcmp(argv[i + 1], "--dry-run") == 0))) {
        long long count = 0, bytes = 0;
        int dry = argc - i == 2;
        rc = pic_prune(&s, dry, &count, &bytes);
        if (rc == 0) {
            printf("%s %lld image%s, %lld bytes\n", dry ? "would prune" : "pruned", count, count == 1 ? "" : "s", bytes);
            rc = pic_prune_files(&s, dry, &count, &bytes);
        }
        if (rc == 0 && count > 0) {
            printf("%s %lld stored file%s, %lld bytes\n", dry ? "would prune" : "pruned", count, count == 1 ? "" : "s", bytes);
        }
    } else {
        pic_close(&s);
        fprintf(stderr, "pic: unknown %s %s\n", strncmp(argv[i], "-", 1) == 0 ? "option" : "command or arguments:", argv[i]);
        return usage();
    }
    if (rc != 0) {
        fprintf(stderr, "pic: %s\n", s.err);
    }
    if (json_events && events.json && events.out) {
        pic_events_set_active(&events);
        pic_subagent_shutdown();
        pic_events_set_active(NULL);
    } else {
        pic_subagent_shutdown();
    }
    pic_close(&s);
    pic_hooks_free(hooks);
    free(verify_command);
    return rc == 0 ? 0 : 1;
}
