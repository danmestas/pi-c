/* pic's only credential code. A key is fetched into a caller buffer just
 * before a request and wiped right after; it is never journaled, logged or
 * put in an error message. Keys come from pic's credential store, the models file (a
 * literal) or an environment variable, in that order: rows of picu_credential
 * in ~/.pic/pic.sqlite, each sealed with ChaCha20-Poly1305 under a master
 * key that never touches the database; a subscription sign-in's tokens are
 * sealed the same way (see "subscription sign-in" below). The master key comes from the
 * platform's secret hooks (platform.h), from the source the store records:
 * on a host a random key kept in the login Keychain (or keyring), else in a
 * 0600 key file; or a passphrase stretched with PBKDF2-HMAC-SHA256. It is
 * fetched only when a stored key is needed, and kept for the life of the
 * process. */
#ifndef PIC_CRED_H
#define PIC_CRED_H

#include <stddef.h>
#include <stdint.h>

/* The size of a buffer that holds any key pic accepts, its NUL included: a
 * key is at most PIC_CRED_KEY_CAP - 1 bytes, at login and at use alike. */
#define PIC_CRED_KEY_CAP 512
/* The size of a buffer for what pic_cred_get returns: an API key, or a
 * subscription's access token (a signed token, longer than any key). */
#define PIC_CRED_TOKEN_CAP 8192
/* The largest subscription credential (its JSON object) pic stores. */
#define PIC_CRED_OAUTH_CAP 32768

/* Fetches PROVIDER's key, in Pi's order: the store's credential for PROVIDER
 * (unlocking the store, which may ask for the passphrase), else LITERAL (the
 * models file's), else the variable ENV. A stored credential that cannot be
 * had is an error: it never falls back to the variable. A stored subscription sign-in gives
 * its access token, refreshed first when it expires within a minute. 0 with
 * the key in buf; 1 when nothing
 * is configured or stored (a server that needs no key); -1 with err (never
 * the value), naming `pic login`, when no key can be had. */
int pic_cred_get(const char *provider, const char *env, const char *literal, char *buf, size_t cap, char *err,
                 size_t errcap);
/* Overwrites n bytes in a way the compiler may not remove. */
void pic_cred_wipe(void *p, size_t n);

/* Seals KEY for PROVIDER into the store (replacing any), unlocking it
 * first, or creating it (a new passphrase) when it has no master key yet. 0,
 * or -1 with err. */
int pic_cred_login(const char *provider, const char *key, char *err, size_t errcap);
/* Removes PROVIDER's stored key: 1 removed, 0 none was stored, -1. */
int pic_cred_logout(const char *provider);
/* Whether PROVIDER has a stored key (no unlock needed): 1 or 0. */
int pic_cred_stored(const char *provider);
/* Calls fn for each stored credential's name and kind ("api_key", or
 * "oauth" for a subscription sign-in), oldest first, until it returns
 * nonzero; used_ms 0 when never used. Values are never read. 0 or -1. */
int pic_cred_each(int (*fn)(void *ctx, const char *name, const char *kind, long long created_ms, long long used_ms),
                  void *ctx);

/* Where a request for PROVIDER would take its credential from, without
 * unlocking anything, in the order pic_cred_get uses: a stored API key or
 * sign-in, the models file's literal, the variable ENV, or nothing. */
typedef enum { PIC_CRED_NONE, PIC_CRED_LITERAL, PIC_CRED_ENV, PIC_CRED_STORED_KEY, PIC_CRED_STORED_OAUTH } pic_cred_source;
pic_cred_source pic_cred_source_of(const char *provider, const char *env, const char *literal);
/* The source in use as a phrase, naming what it shadows: "stored key (in use;
 * FOO_API_KEY also set)", "FOO_API_KEY (in use)", or "none". */
void pic_cred_describe(const char *provider, const char *env, const char *literal, char *out, size_t cap);

/* ---- named keys -----------------------------------------------------------
 * A provider may hold several keys. Its own row (named PROVIDER, the label
 * "default") is the one `pic login` has always written; more are rows named
 * PROVIDER:LABEL, each sealed under its own name. The variable is the label
 * "env" and the models file's literal "file". Which one a request uses: the
 * label given for this run (pic_cred_override), else the setting
 * activeKey:PROVIDER, else the provider's own row, else its oldest named row,
 * else the models file's literal, else the variable. */
#define PIC_CRED_NAME_CAP 160
/* A rule's pattern (a model id, "provider/id", with any number of '*') is at most this less one. */
#define PIC_CRED_RULE_CAP 160
#define PIC_CRED_LABEL_CAP 40
/* A provider name is at most PIC_CRED_PROVIDER_CAP - 1 bytes and has no ':'
 * (pic_model's provider field is this size). */
#define PIC_CRED_PROVIDER_CAP 64
/* LABEL is 1-32 of a-z, 0-9, '-' and '_', and not "env" or "file". 0, or -1 with err. */
int pic_cred_label_check(const char *label, char *err, size_t errcap);
/* Seals KEY as PROVIDER's key LABEL (NULL or "default": its own row), as pic_cred_login does. */
int pic_cred_login_as(const char *provider, const char *label, const char *key, char *err, size_t errcap);
/* Whether PROVIDER's key LABEL (NULL or "default": its own row) is stored and is KEY, opening
 * the store to compare (never handing the value out): 1, 0 (not stored, or another key), or -1
 * with err when the store cannot be opened. */
int pic_cred_same(const char *provider, const char *label, const char *key, char *err, size_t errcap);
/* Which credential a request used: its name (the health key: a row's name,
 * env:VAR:HASH or file:PROVIDER:HASH, HASH twelve hex digits of a salted
 * hash of the value) and its label. */
typedef struct {
    char name[PIC_CRED_NAME_CAP];
    char label[PIC_CRED_LABEL_CAP];
    char rule[PIC_CRED_RULE_CAP]; /* the rule that chose it (pic_cred_model's), "" when none did */
} pic_cred_used;
/* pic_cred_get, saying which credential it gave (USED may be NULL). */
int pic_cred_get_as(const char *provider, const char *env, const char *literal, char *buf, size_t cap, pic_cred_used *used,
                    char *err, size_t errcap);
/* The label PROVIDER's requests use for this process only (`--key`, RPC's
 * set_credential); a NULL label clears PROVIDER's, a NULL provider all.
 * -1 when it cannot be kept (every slot taken, or a name too long), else 0. */
int pic_cred_override(const char *provider, const char *label);
/* ---- keys from a command ----------------------------------------------------
 * A stored key of kind "command" holds, sealed, a command whose first line of output is the key
 * (a secret manager's: pass show ..., op read ...). It runs when a request needs the key, through
 * the platform's key_command; the value is held in memory for five minutes and never written. A
 * refused request (401, 403) runs it again: a new value is sent once more, the same one is a real
 * refusal. A new value starts with no health and no expiry, and is noted as rotated. */
/* Seals COMMAND as PROVIDER's key LABEL (NULL or "default": its own row). 0, or -1 with err. */
int pic_cred_login_command(const char *provider, const char *label, const char *command, char *err, size_t errcap);
/* For a request PROVIDER is about to send again after a refusal: when its key is a command, runs it
 * again; 1 with the new value in buf when it changed, 0 when it is not a command key or printed the
 * same, -1 with err. */
int pic_cred_rerun(const char *provider, const char *env, const char *literal, char *buf, size_t cap, char *err,
                   size_t errcap);

/* ---- expiry ------------------------------------------------------------------
 * A key's expiry: read from the provider where its free check says (provider), else recorded once
 * (pic auth expires, --expires). Kept by the credential's name (its health name); a new value, or
 * the key's removal, clears it. */
/* Sets NAME's expiry to MS (0 removes it), from SOURCE ("provider" or "recorded"). 0 or -1. */
int pic_cred_expiry_set(const char *name, long long ms, const char *source);
/* NAME's expiry into *MS and SOURCE (cap bytes), and when its command last printed a new value into
 * *ROTATED (may be NULL; 0 never): 1, or 0 when none is recorded. */
int pic_cred_expiry_of(const char *name, long long *ms, char *source, size_t cap, long long *rotated);
/* WHEN as an expiry: YYYY-MM-DD (the end of that day, UTC), a full RFC 3339 time, Nd from NOW_MS, or
 * never (0). 0 with *MS, or -1. */
int pic_cred_expiry_parse(const char *when, long long now_ms, long long *ms);

/* ---- local budget caps and spend -------------------------------------------
 * An optional user-recorded dollar cap per credential ("monthly" UTC calendar
 * month, or "total" across all journals in picu_workspace), kept alongside
 * expiry in picu_credential_meta; gone with the key or a new value. */
/* Sets NAME's budget cap (amount <= 0 clears it); period is "monthly" or "total". 0 or -1. */
int pic_cred_budget_set(const char *name, double amount, const char *period);
/* NAME's budget cap into *AMOUNT and PERIOD (cap bytes): 1 if set, 0 if none. */
int pic_cred_budget_of(const char *name, double *amount, char *period, size_t cap);
/* Parses SPEC: "50", "$50", "50/mo", "50 monthly", "100 total", or "none"/"0"/"off" (0). 0 or -1. */
int pic_cred_budget_parse(const char *spec, double *amount, char *period, size_t period_cap);

typedef struct {
    char name[PIC_CRED_NAME_CAP];
    double cost_30d;
    double cost_month;
    double cost_total;
    long long turns_7d;
    long long turns_30d;
    long long turns_total;
} pic_cred_spend;
/* Scans every readable workspace journal listed in picu_workspace for per-credential
 * spend and turn counts. Returns the count (with malloc'd array in *out; caller frees), or -1. */
int pic_cred_spend_all(long long now_ms, pic_cred_spend **out);
const pic_cred_spend *pic_cred_spend_find(const pic_cred_spend *arr, int n, const char *name);

/* ---- rules: a model family to a key ----------------------------------------
 * A rule (the setting keyFor:PATTERN, its value a label) says which of a provider's keys the models
 * matching PATTERN use: a model id with '*' standing for any run of characters (vendor/big-*).
 * It names a key of that provider only; a rule never sends a model elsewhere. Which key a
 * request uses: the label for this process (pic_cred_override: --key, a conversation's own, RPC's
 * set_credential), else the rule for the model given to pic_cred_model (an exact pattern, then the
 * longest that matches), else activeKey:PROVIDER and the rest of the order above. */
typedef struct {
    char pattern[PIC_CRED_RULE_CAP];
    char label[PIC_CRED_LABEL_CAP];
} pic_cred_rule;
/* The model this process's next requests are for ("provider/id"; NULL: none), so its provider's key
 * follows the rules. */
void pic_cred_model(const char *model);
/* Every rule, by pattern, into *out (malloc'd; free it): how many, or -1. */
int pic_cred_rules(pic_cred_rule **out);
/* The rule of RULES[0..N) for MODEL: an exact pattern, else the longest that matches; NULL. */
const pic_cred_rule *pic_cred_rule_for(const pic_cred_rule *rules, int n, const char *model);
/* Sets PATTERN's rule to LABEL (NULL removes it) for PROVIDER, whose key LABEL must be (ENV and
 * LITERAL as a request has them). PATTERN must be PROVIDER/..., and a pattern of the same length that
 * could match the same models is refused, naming it. 1 changed, 0 already so, -1 with err. */
int pic_cred_rule_set(const char *provider, const char *pattern, const char *label, const char *env, const char *literal,
                      char *err, size_t errcap);

/* Whether PROVIDER has the key LABEL (default, a stored name, env when ENV is
 * set, file when LITERAL is given): 1 or 0. */
int pic_cred_has(const char *provider, const char *label, const char *env, const char *literal);
/* Rewrites MSG in place so that no part of KEY that a provider might quote
 * survives: the whole key, its first eight or its last four characters,
 * anywhere, each with the token around it, become "[key]". */
void pic_cred_scrub(char *msg, const char *key);
/* Makes LABEL PROVIDER's active key (the setting activeKey:PROVIDER), when
 * PROVIDER has it (ENV and LITERAL as a request has them). 0, or -1 with err. */
int pic_cred_use(const char *provider, const char *label, const char *env, const char *literal, char *err, size_t errcap);
/* What is recorded of the key LABEL (NULL or "default": PROVIDER's own), read as a verdict with no check
 * sent: 1 when it was refused (the words in `words`: 'NAME refused the key "default" (HTTP 401:
 * ...)'), 2 when it is out of credit or limited (words likewise), else 0 with words empty. */
int pic_cred_verdict(const char *provider, const char *label, char *words, size_t cap);
/* One of PROVIDER's credentials, as pic_cred_entries lists them. */
typedef struct {
    const char *provider, *label, *name;
    const char *kind; /* "api_key", "oauth", "env" or "file" */
    const char *env;  /* the variable, for "env" */
    int active;       /* the one a request would use */
    long long created_ms, used_ms; /* stored rows only; 0 otherwise */
} pic_cred_entry;
/* Calls fn for each of PROVIDER's credentials: its own row, its named rows
 * (oldest first), the variable ENV when set and the models file's LITERAL
 * when given, until fn returns nonzero. Values are never handed out. 0 or -1. */
int pic_cred_entries(const char *provider, const char *env, const char *literal,
                     int (*fn)(void *ctx, const pic_cred_entry *e), void *ctx);

/* ---- what pic remembers of a key ------------------------------------------
 * Recorded from real replies, per credential name, in picu_credential_health;
 * never with key text. A transient failure (a 5xx, an overload, a short 429)
 * or another refusal says nothing about the key and changes nothing. */
typedef enum {
    PIC_KEY_UNKNOWN,   /* nothing recorded */
    PIC_KEY_OK,        /* the last reply came back */
    PIC_KEY_INVALID,   /* refused: 401, 403 */
    PIC_KEY_CREDIT,    /* out of credit or quota */
    PIC_KEY_LIMITED,   /* rate-limited until until_ms */
    PIC_KEY_TRANSIENT, /* retried as before */
    PIC_KEY_OTHER      /* any other failure */
} pic_key_state;
#define PIC_QUOTA_MAX_WINDOWS 8
#define PIC_CRED_WINDOWS_CAP 2048

/* One normalized rolling quota or rate-limit window observed from a provider's
 * response headers or explicit usage probe. */
typedef struct {
    char label[24];      /* "5h", "7d", "month", "rpm", "itpm", "otpm", "tpm" */
    double used_pct;     /* 0..100, or -1 when unknown */
    long long remaining; /* -1 when percentage-only */
    long long limit;     /* -1 when percentage-only */
    char unit[16];       /* "pct", "requests", "tokens" */
    long long reset_ms;  /* unix ms, 0 when unknown */
    long long observed_ms; /* unix ms */
    char source[16];     /* "header" or "probe" */
} pic_quota_window;

typedef struct {
    pic_key_state state;
    int status;               /* the HTTP status it was learnt from; 0 none */
    long long until_ms;       /* limited: when it lifts */
    long long checked_ms;     /* when it was learnt; for a failure, since when */
    double remaining;         /* credit left, when a provider says */
    int has_remaining;
    char currency[8];         /* remaining's unit: "$", "\xc2\xa5", a code; "" is "$" */
    long long probed_ms;      /* when a free check last ran, whatever it learnt; 0 never */
    long long expires_ms;     /* a free check's word on when the key expires; 0 none (not stored here) */
    long long answered_ms;    /* when a request's reply last came back; 0 never */
    long long valid_ms;       /* when a free check last said the key is valid; 0 never */
    char reason[200];         /* the provider's words, short */
    char windows_json[PIC_CRED_WINDOWS_CAP]; /* normalized JSON array of quota windows, or "" */
    int has_windows;          /* 1 when windows_json should replace stored windows */
} pic_key_health;
/* "ok", "invalid", "credit", "limited", "transient", "other" or "unknown". */
const char *pic_key_state_name(pic_key_state s);
/* Records H for NAME (ok, invalid, credit and limited only; checked_ms is
 * now when 0; a failure already recorded keeps its first time). 0 or -1. */
int pic_cred_health_note(const char *name, const pic_key_health *h);
/* NAME's state into h: 1, or 0 with h->state PIC_KEY_UNKNOWN when none is kept. */
int pic_cred_health_of(const char *name, pic_key_health *h);
/* Notes that a free check of NAME ran at NOW_MS and learnt nothing about the
 * key (no answer, a status that says nothing): a key with no record gets
 * "other" with STATUS and REASON; one with a record keeps it. 0 or -1. */
int pic_cred_health_probed(const char *name, long long now_ms, int status, const char *reason);
/* The name the credential in use for PROVIDER is kept under, without
 * opening anything (pic_cred_get_as would give the same): 0, or -1 when there
 * is none. */
int pic_cred_active(const char *provider, const char *env, const char *literal, pic_cred_used *out);

/* How a refused request is read, and the words for a key's state: a bundled
 * component knows each vendor's wording (patterns as data) and decides the
 * swap prompt's choices; the composition root registers it. Core only
 * dispatches, and with nothing registered falls back on the status alone
 * and plain words. classify fills h (state, reason, until_ms) from the
 * status, the error body and its message, the rate-limit header lines and
 * Retry-After; message is the error a request ends with; headline the swap
 * prompt's first line; offers its choices as letters (s another key, only
 * with HAVE_OTHER; m another model; w wait; l log in again); phrase a
 * state for a list; alert the footer's warning ("" none); bad whether the
 * key should not be used now. No text ever holds a key. */
typedef struct {
    void (*classify)(const char *provider, int status, const char *body, const char *message, const char *ratelimit,
                     const char *retry_after, long long now_ms, pic_key_health *h);
    void (*message)(const char *provider, const char *label, const pic_key_health *h, long long now_ms, char *out,
                    size_t cap);
    void (*headline)(const char *provider, const char *label, const pic_key_health *h, long long now_ms, char *out,
                     size_t cap);
    const char *(*offers)(pic_key_state state, int have_other);
    void (*phrase)(const pic_key_health *h, long long now_ms, char *out, size_t cap);
    void (*alert)(const pic_key_health *h, long long now_ms, char *out, size_t cap);
    int (*bad)(const pic_key_health *h, long long now_ms);
    void (*until)(long long until_ms, long long now_ms, char *out, size_t cap);
    int (*parse_windows)(const char *provider, const char *ratelimit, const char *source, long long now_ms,
                         char *out_json, size_t cap);
    void (*windows_inline)(const pic_quota_window *w, int n, long long now_ms, int *exhausted, char *out, size_t cap);
    void (*windows_cli)(const pic_quota_window *w, int n, long long now_ms, char *out, size_t cap);
    void (*windows_detail)(const pic_quota_window *w, int n, long long now_ms, char *out, size_t cap);
    void (*meter)(double rem_pct, int width, char *out, size_t cap);
    void (*age_str)(long long at_ms, long long now_ms, char *out, size_t cap);
} pic_cred_health_ops;
void pic_cred_health_register(const pic_cred_health_ops *ops);
void pic_cred_classify(const char *provider, int status, const char *body, const char *message, const char *ratelimit,
                       const char *retry_after, long long now_ms, pic_key_health *h);
void pic_cred_failure_message(const char *provider, const char *label, const pic_key_health *h, long long now_ms,
                              char *out, size_t cap);
void pic_cred_key_headline(const char *provider, const char *label, const pic_key_health *h, long long now_ms, char *out,
                           size_t cap);
const char *pic_cred_key_offers(pic_key_state state, int have_other);
void pic_cred_key_phrase(const pic_key_health *h, long long now_ms, char *out, size_t cap);
void pic_cred_key_alert(const pic_key_health *h, long long now_ms, char *out, size_t cap);
int pic_cred_key_bad(const pic_key_health *h, long long now_ms);
/* "15:45 (38 min)". */
void pic_cred_key_until(long long until_ms, long long now_ms, char *out, size_t cap);
/* Parses vendor rate-limit/quota header lines into a normalized JSON array in out_json.
 * Returns the number of windows parsed (0 when none or no parser registered). */
int pic_cred_parse_windows(const char *provider, const char *ratelimit, const char *source, long long now_ms,
                           char *out_json, size_t cap);
/* Decodes a stored windows_json array into out[0..max): returns count (0 when empty/invalid). */
int pic_cred_windows_decode(const char *json, pic_quota_window *out, int max);
/* Display helpers dispatched through registered health ops. */
void pic_cred_windows_inline(const pic_quota_window *w, int n, long long now_ms, int *exhausted, char *out, size_t cap);
void pic_cred_windows_cli(const pic_quota_window *w, int n, long long now_ms, char *out, size_t cap);
void pic_cred_windows_detail(const pic_quota_window *w, int n, long long now_ms, char *out, size_t cap);
void pic_cred_meter(double rem_pct, int width, char *out, size_t cap);
void pic_cred_age_str(long long at_ms, long long now_ms, char *out, size_t cap);

/* ---- subscription sign-in ---------------------------------------------------
 * The flows are provider code, outside core: the composition root registers
 * them here. A subscription credential is a JSON object with at least
 * "access" (the bearer token), "refresh" and "expires" (ms since the epoch);
 * the flow may keep more fields in it. It is sealed whole, like a key. */
#define PIC_CRED_NO_BROWSER 1  /* print the URL and take a pasted code; open no browser */
#define PIC_CRED_NO_TERMINAL 2 /* messages to stderr and nothing pasted: stdout is a protocol (RPC) */
#define PIC_CRED_PIPE 4        /* the terminal interface's child: JSON lines out, pasted lines on stdin */
typedef struct {
    /* PROVIDER's sign-in label ("Sign in with ..."), or NULL when it has none. */
    const char *(*label)(const char *provider);
    /* Signs in on the terminal (FLAGS: PIC_CRED_NO_BROWSER, PIC_CRED_NO_TERMINAL). 0 with *kind
     * ("oauth", or "api_key" for a flow that hands back a key) and *secret
     * (malloc'd: the credential JSON, or the key; the caller wipes and frees
     * it); -1 with err. */
    int (*login)(const char *provider, int flags, const char **kind, char **secret, char *err, size_t errcap);
    /* Exchanges CRED's refresh token: 0 with the new credential JSON in *out
     * (malloc'd); -1 with err, never a token in it. */
    int (*refresh)(const char *provider, const char *cred, char **out, char *err, size_t errcap);
    /* The only address prefix (scheme, host, "/") PROVIDER's subscription
     * token may be sent to, or NULL when its sign-in stores a plain key. */
    const char *(*origin)(const char *provider);
} pic_cred_oauth_ops;
void pic_cred_oauth_register(const pic_cred_oauth_ops *ops);
/* Where PROVIDER's subscription token may be sent (cred ops' origin), or NULL. */
const char *pic_cred_oauth_origin(const char *provider);
/* PROVIDER's sign-in label, or NULL when it has no subscription sign-in. */
const char *pic_cred_oauth_label(const char *provider);
/* Unlocks the store (or makes it), runs PROVIDER's sign-in and seals what it
 * returns. 0, or -1 with err. */
int pic_cred_oauth_login(const char *provider, int flags, char *err, size_t errcap);
/* After a request was refused with STALE (the access token it sent): the
 * current access token in buf, refreshed unless another process already
 * replaced STALE. One process refreshes at a time (a lock beside the user
 * database), so a refresh token that rotates is spent once. 0, or -1 with
 * err. */
int pic_cred_refresh(const char *provider, const char *stale, char *buf, size_t cap, char *err, size_t errcap);
/* A key check pic_cred_get and pic_cred_login share: 0, or -1 with err
 * (never the value) when KEY is empty, too long or not header-safe. */
int pic_cred_check(const char *what, const char *key, char *err, size_t errcap);
/* A key a person pasted, by its shape: 0, or -1 with err when it is plainly something else: a web
 * address (http:// or https://), or a file path (~/ ./ ../, or a / that names a file that exists; a key
 * may begin with a '/'). Only a pasted bearer key is judged; callers offer a way past. */
int pic_cred_shape(const char *what, const char *key, char *err, size_t errcap);
/* Stores KEY as PROVIDER's own key exactly as given: no trimming (a Basic password is not a paste). */
int pic_cred_login_exact(const char *provider, const char *key, char *err, size_t errcap);
/* Whether TEXT, as a whole, is one token of a known API key's shape (sk-..., gsk_..., xai-..., AIza...)
 * and long enough to be one: 1 or 0. For a message typed at the prompt by mistake. */
int pic_cred_keyshaped(const char *text);
/* IN without the spaces, tabs and line breaks at its edges, copied to OUT (at
 * most CAP - 1 bytes): its length. A paste's edges are not part of the key. */
size_t pic_cred_trim(const char *in, char *out, size_t cap);

/* Whether a request for PROVIDER (with the model's ENV and LITERAL) would
 * read the store while it is still locked: 1 or 0. An interface uses it to
 * ask for the passphrase before it starts a request in a child. */
int pic_cred_needs_unlock(const char *provider, const char *env, const char *literal);
/* Unlocks the store now (asking for the passphrase if need be). 0, or -1
 * with err; a wrong passphrase is an error, never a garbage key. */
int pic_cred_unlock(char *err, size_t errcap);
/* Before admitting a request or starting a detached run: checks whether PROVIDER's chosen
 * credential (using MODEL for keyFor rules and LABEL as an explicit override when non-NULL,
 * else the process's own) is available, without unlocking the store or mutating process-global
 * state. 0 when ready (or needs no key); -1 with err naming the missing variable or label
 * (never a secret value). */
int pic_cred_preflight(const char *provider, const char *env, const char *literal, const char *model,
                       const char *label, char *err, size_t errcap);
/* Before a request: verifies PROVIDER's chosen credential is available (env-pinned or missing
 * credentials fail immediately, naming the variable), and when it is sealed and the store is
 * locked, opens it (asking for the passphrase if need be), so a request that cannot have its key
 * fails before anything is journaled. 0 when ready (or needs no key); PIC_CRED_NO_TTY when there
 * is no terminal to ask on, with err one sentence naming the ways out; -1 with err otherwise. */
#define PIC_CRED_NO_TTY (-2)
int pic_cred_ready(const char *provider, const char *env, const char *literal, char *err, size_t errcap);
/* Unlocks the store with PASS (N bytes) given by the caller instead of asked (RPC's unlock); a
 * store with no master key yet is made with it, and *created says so. 0, or -1 with err (a
 * wrong passphrase). */
int pic_cred_unlock_with(const char *pass, size_t n, int *created, char *err, size_t errcap);
/* Forgets the master key record and every row sealed under it: the stored keys and sign-ins
 * (with their health and any choice of one), remote control's keys and paired phones. Settings,
 * sessions and trust stay. The way out of a forgotten passphrase. 0, or -1 with err. */
int pic_cred_reset(char *err, size_t errcap);
/* The store's state, asking nothing: PIC_CRED_NEW (no master key yet, so a
 * new passphrase is wanted), PIC_CRED_LOCKED, or PIC_CRED_OPEN. */
enum { PIC_CRED_NEW, PIC_CRED_LOCKED, PIC_CRED_OPEN };
int pic_cred_state(void);
/* Unlocks the store, or makes it when it is new (the passphrase from the
 * platform's secret_key, as always). 0, or -1 with err. */
int pic_cred_prepare(char *err, size_t errcap);

/* Opens the store, or makes it, when that needs no one to type a passphrase
 * (its key is in the Keychain or a key file, or the passphrase comes from
 * --passphrase-fd or a command). 0 open; 1 a typed passphrase is needed (it
 * asks nothing); -1 with err (the source refused). */
int pic_cred_quiet(char *err, size_t errcap);
/* --passphrase-fd: a passphrase is read a line at a time from FD. */
void pic_cred_passphrase_fd(int fd);
/* The unlocked store's key source ("keychain", "file", "passphrase"), or "". */
const char *pic_cred_source_name(void);
/* Moves the master key to TARGET ("passphrase", or a source the platform
 * keeps a key in: on a host "keychain" or "file"; NULL: the platform's
 * choice of those), resealing every sealed row (credentials and
 * remote control's keys and devices) in one transaction, unlocking first;
 * the old source stays readable until the commit, and is dropped after it. A
 * new store is made in TARGET. SOURCE gets the source used; *SKIPPED rows
 * that did not open under the old key either, left as they were. 0; 2 when
 * the key is already there; -1 with err. */
int pic_cred_rekey(const char *target, char *source, size_t scap, int *skipped, char *err, size_t errcap);
/* The offer to stop asking for a typed passphrase: due once a process unlocks
 * a passphrase store with one typed at a prompt, unless declined before.
 * An interface registers FN to ask at once (cred calls it right after such
 * an unlock), or checks pic_cred_offer_due itself; the answer is recorded
 * with pic_cred_offer_answer (no: never offered again). */
void pic_cred_offer_register(void (*fn)(void));
int pic_cred_offer_due(void);
void pic_cred_offer_answer(int yes);

/* Handing the unlocked master key to a child pic (the interface's request
 * processes) without asking again, and without it touching argv, the
 * environment's values, the journal or any file:
 *   the parent calls pic_cred_handoff() before fork; it returns the read end
 *   of a pipe that already holds the 32 key bytes (write end closed), or -1
 *   when the store is not unlocked. The fd is close-on-exec; the child clears
 *   that and sets PIC_KEY_FD to its number (only the number is in the
 *   environment), and the parent closes its copy after fork.
 *   the child calls pic_cred_adopt() first thing: it reads the bytes, closes
 *   the fd and unsets PIC_KEY_FD, so nothing it runs inherits either. The
 *   bytes are checked against the store's verifier before first use.
 * A pipe holds the bytes only in the kernel; nothing reaches a disk. */
int pic_cred_handoff(void);
void pic_cred_adopt(void);

/* Sealing a component's own rows under the master key (remote control's keys and devices,
 * docs/design/remote-protocol.md): box seals N bytes of PT bound to AAD into OUT (N +
 * PIC_CRED_OVERHEAD bytes), unbox opens them into PT. Both need the store unlocked
 * (pic_cred_unlock or pic_cred_prepare first) and ask for nothing. 0, or -1 with err (unbox: a
 * row that does not open under this key, with PT wiped). */
int pic_cred_box(const char *aad, const void *pt, size_t n, unsigned char *out, char *err, size_t errcap);
int pic_cred_unbox(const char *aad, const unsigned char *in, size_t n, void *pt, char *err, size_t errcap);

/* ---- the primitives, exposed for the unit tests ------------------------ */
#define PIC_CRED_KEY 32
#define PIC_CRED_NONCE 12
#define PIC_CRED_TAG 16
#define PIC_CRED_OVERHEAD (PIC_CRED_NONCE + PIC_CRED_TAG)
/* Seals N bytes of PT under KEY with AAD bound: out gets nonce, ciphertext
 * and tag (N + PIC_CRED_OVERHEAD bytes), with a fresh random nonce. 0 or -1
 * (no entropy). */
int pic_cred_seal(const unsigned char key[PIC_CRED_KEY], const char *aad, const void *pt, size_t n, unsigned char *out);
/* Opens what pic_cred_seal made (N bytes in all) into pt (N -
 * PIC_CRED_OVERHEAD bytes): 0, or -1 with pt wiped when the key, the AAD or
 * any byte is wrong. */
int pic_cred_open(const unsigned char key[PIC_CRED_KEY], const char *aad, const unsigned char *in, size_t n, void *pt);
/* PBKDF2-HMAC-SHA256 to a 32-byte key. */
void pic_cred_kdf(const void *pass, size_t n, const unsigned char *salt, size_t saltn, uint32_t iterations,
                  unsigned char out[PIC_CRED_KEY]);
/* Forgets the cached master key (tests). */
void pic_cred_lock(void);

#endif
