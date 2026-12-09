#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include "bearssl.h"
#include "cred.h"
#include "platform.h"
#include "userdb.h"

/* PBKDF2-HMAC-SHA256 for a passphrase: OWASP's 2023 floor for this KDF.
 * Nothing memory-hard is vendored; the count is stored per store, so it can
 * rise later without breaking an old one. */
#define KDF_NAME "pbkdf2-sha256"
#define KDF_ITERATIONS 600000u
#define SALT_BYTES 16
#define VERIFIER_TEXT "pic credential store"
/* AADs: the verifier's and a provider key's live in separate namespaces
 * (a provider is bound as "key:NAME"), so no provider name can make one
 * pass for the other. */
#define VERIFIER_AAD "verifier:picu_credential_key"
#define KEY_AAD "key:"
#define SECRET_CAP 512

static unsigned char master[PIC_CRED_KEY];
static int unlocked;
static unsigned char handed[PIC_CRED_KEY]; /* a key a parent handed over, not yet checked */
static int have_handed;
static int wipe_registered;
static int no_terminal; /* the last ask for the passphrase failed for want of a terminal */
static const char *given; /* a passphrase given by the caller (pic_cred_unlock_with), not asked */
static size_t given_n;

void pic_cred_wipe(void *p, size_t n) {
    volatile unsigned char *v = p;
    while (n--) {
        *v++ = 0;
    }
}

static void wipe_all(void) {
    pic_cred_wipe(master, sizeof master);
    pic_cred_wipe(handed, sizeof handed);
    unlocked = have_handed = 0;
}

void pic_cred_lock(void) { wipe_all(); }

/* Host only: once a master key or a plaintext key is in memory, no core
 * dump may carry it. */
static void no_core(void) {
    struct rlimit rl = {0, 0};
    (void)setrlimit(RLIMIT_CORE, &rl);
}

/* The AAD a provider's key is sealed under. */
static void key_aad(const char *provider, char *out, size_t cap) { (void)snprintf(out, cap, KEY_AAD "%s", provider); }

static void remember(const unsigned char key[PIC_CRED_KEY]) {
    no_core();
    memcpy(master, key, PIC_CRED_KEY);
    unlocked = 1;
    if (!wipe_registered) {
        wipe_registered = 1;
        (void)atexit(wipe_all);
    }
}

/* ---- primitives ---------------------------------------------------------- */

/* The one source of nonces and salts: the platform's entropy (the OS RNG on
 * a host), at most 256 bytes a call. */
static int random_bytes(void *buf, size_t n) { return pic_platform_get()->entropy(buf, n); }

int pic_cred_seal(const unsigned char key[PIC_CRED_KEY], const char *aad, const void *pt, size_t n, unsigned char *out) {
    unsigned char *nonce = out, *body = out + PIC_CRED_NONCE, *tag = out + PIC_CRED_NONCE + n;
    if (random_bytes(nonce, PIC_CRED_NONCE) != 0) {
        return -1;
    }
    memcpy(body, pt, n);
    br_poly1305_ctmul_run(key, nonce, body, n, aad, strlen(aad), tag, br_chacha20_ct_run, 1);
    return 0;
}

int pic_cred_open(const unsigned char key[PIC_CRED_KEY], const char *aad, const unsigned char *in, size_t n, void *pt) {
    unsigned char tag[PIC_CRED_TAG], diff = 0;
    size_t len;
    if (n < PIC_CRED_OVERHEAD) {
        return -1;
    }
    len = n - PIC_CRED_OVERHEAD;
    memcpy(pt, in + PIC_CRED_NONCE, len);
    br_poly1305_ctmul_run(key, in, pt, len, aad, strlen(aad), tag, br_chacha20_ct_run, 0);
    for (size_t i = 0; i < PIC_CRED_TAG; i++) {
        diff |= (unsigned char)(tag[i] ^ in[PIC_CRED_NONCE + len + i]);
    }
    if (diff != 0) {
        pic_cred_wipe(pt, len);
        return -1;
    }
    return 0;
}

void pic_cred_kdf(const void *pass, size_t n, const unsigned char *salt, size_t saltn, uint32_t iterations,
                  unsigned char out[PIC_CRED_KEY]) {
    br_hmac_key_context kc;
    br_hmac_context hc;
    unsigned char u[PIC_CRED_KEY], one[4] = {0, 0, 0, 1};
    br_hmac_key_init(&kc, &br_sha256_vtable, pass, n);
    br_hmac_init(&hc, &kc, 0);
    br_hmac_update(&hc, salt, saltn);
    br_hmac_update(&hc, one, 4);
    br_hmac_out(&hc, u);
    memcpy(out, u, PIC_CRED_KEY);
    for (uint32_t i = 1; i < iterations; i++) {
        br_hmac_init(&hc, &kc, 0);
        br_hmac_update(&hc, u, sizeof u);
        br_hmac_out(&hc, u);
        for (size_t k = 0; k < PIC_CRED_KEY; k++) {
            out[k] ^= u[k];
        }
    }
    pic_cred_wipe(u, sizeof u);
    pic_cred_wipe(&kc, sizeof kc);
    pic_cred_wipe(&hc, sizeof hc);
}

/* ---- the master key ------------------------------------------------------ */

static long long cred_now_ms(void) { return (long long)(pic_platform_get()->wall_ns() / 1000000); }

/* Where the passphrase comes from when no one types it: --passphrase-fd, or
 * a command (PIC_PASSPHRASE_COMMAND, else the setting passphraseCommand). */
static int pass_fd = -1;
static char pass_cmd[1024];
static char store_source[32]; /* the unlocked store's key source */
static int typed;              /* this process unlocked it with a passphrase typed at a prompt */
static int offered;
static void (*offer_fn)(void);

void pic_cred_passphrase_fd(int fd) { pass_fd = fd; }

static const char *pass_command(void) {
    const char *env = getenv("PIC_PASSPHRASE_COMMAND");
    char *set;
    if (env && *env) {
        return env;
    }
    if ((set = pic_setting("passphraseCommand")) && *set) {
        (void)snprintf(pass_cmd, sizeof pass_cmd, "%s", set);
        free(set);
        return pass_cmd;
    }
    free(set);
    return NULL;
}

/* The secret from the platform's SOURCE, as a 32-byte key: stretched when it
 * is a passphrase. *HOW (may be NULL) says how it came. 0, or -1 with err. */
static int source_key(const char *source, int fresh, const unsigned char *salt, size_t saltn, uint32_t iterations,
                      unsigned char key[PIC_CRED_KEY], int *how, char *err, size_t errcap) {
    const pic_platform *p = pic_platform_get();
    unsigned char secret[SECRET_CAP];
    char id[1024] = "";
    pic_secret_ask ask;
    size_t len = 0;
    int got = PIC_SECRET_PASSPHRASE, rc = -1;
    char why[200] = "";
    no_terminal = 0;
    if (given && strcmp(source, "passphrase") == 0) { /* pic_cred_unlock_with's passphrase */
        if (how) {
            *how = PIC_SECRET_PASSPHRASE;
        }
        pic_cred_kdf(given, given_n, salt, saltn, iterations, key);
        return 0;
    }
    if (!p->secret_key) {
        (void)snprintf(err, errcap, "this build has no source for the credential store's key");
        return -1;
    }
    (void)pic_userdb_path(id, sizeof id);
    ask.source = source;
    ask.id = id;
    ask.fresh = fresh;
    ask.fd = pass_fd;
    ask.command = strcmp(source, "passphrase") == 0 && pass_fd < 0 ? pass_command() : NULL;
    if (p->secret_key(&ask, secret, sizeof secret, &len, &got, why, sizeof why) != 0) {
        no_terminal = strcmp(why, PIC_NO_TERMINAL) == 0;
        (void)snprintf(err, errcap, "cannot unlock the credential store: %s", why[0] ? why : "no key");
    } else if (got != PIC_SECRET_KEY) {
        pic_cred_kdf(secret, len, salt, saltn, iterations, key);
        rc = 0;
    } else if (len == PIC_CRED_KEY) {
        memcpy(key, secret, PIC_CRED_KEY);
        rc = 0;
    } else {
        (void)snprintf(err, errcap, "the credential store's key source gave a key of the wrong size");
    }
    if (how) {
        *how = got;
    }
    pic_cred_wipe(secret, sizeof secret);
    return rc;
}

/* A new master key for the source WANT (NULL: the platform's choice for a
 * new store, or a passphrase when one is given without a terminal): the key,
 * the source's name, and the salt and iterations a passphrase is stretched
 * with (iterations 0: a raw key, no salt). kept: the platform keeps it, and
 * must drop it if the store does not take it. 0; 1 when QUIET and it would
 * take a typed passphrase; -1 with err. */
typedef struct {
    unsigned char key[PIC_CRED_KEY], salt[SALT_BYTES];
    char source[32];
    uint32_t iterations;
    int kept, how;
} new_master;

static int make_key(const char *want, int quiet, new_master *nm, char *err, size_t errcap) {
    const pic_platform *p = pic_platform_get();
    char id[1024] = "";
    int r = 1;
    memset(nm, 0, sizeof *nm);
    nm->how = PIC_SECRET_KEY;
    (void)pic_userdb_path(id, sizeof id);
    if ((want && strcmp(want, "passphrase") == 0) || (!want && (given || pass_fd >= 0 || pass_command()))) {
        (void)snprintf(nm->source, sizeof nm->source, "passphrase");
    } else if (!p->secret_keep) {
        (void)snprintf(nm->source, sizeof nm->source, "passphrase");
    } else {
        if (random_bytes(nm->key, sizeof nm->key) != 0) {
            (void)snprintf(err, errcap, "no entropy for the credential store's key");
            return -1;
        }
        r = p->secret_keep(want, id, nm->key, sizeof nm->key, nm->source, sizeof nm->source, err, errcap);
        if (r < 0) {
            pic_cred_wipe(nm, sizeof *nm);
            return -1;
        }
        nm->kept = r == 0;
    }
    if (r == 1) { /* fetched from the source the platform named */
        int pass = strcmp(nm->source, "passphrase") == 0;
        if (pass && quiet && pass_fd < 0 && !pass_command()) {
            return 1;
        }
        if (pass && random_bytes(nm->salt, sizeof nm->salt) != 0) {
            (void)snprintf(err, errcap, "no entropy for the credential store's salt");
            return -1;
        }
        nm->iterations = pass ? KDF_ITERATIONS : 0;
        if (source_key(nm->source, 1, nm->salt, sizeof nm->salt, nm->iterations, nm->key, &nm->how, err, errcap) != 0) {
            pic_cred_wipe(nm, sizeof *nm);
            return -1;
        }
    }
    return 0;
}

static void drop_key(const char *source) {
    const pic_platform *p = pic_platform_get();
    char id[1024] = "";
    if (p->secret_drop && strcmp(source, "passphrase") != 0 && pic_userdb_path(id, sizeof id) == 0) {
        p->secret_drop(source, id);
    }
}

/* Writes NM's record into picu_credential_key (INSERT: the store's first). 0, or -1 with err. */
static int write_record(sqlite3 *db, const new_master *nm, int insert, char *err, size_t errcap) {
    unsigned char verifier[sizeof VERIFIER_TEXT - 1 + PIC_CRED_OVERHEAD];
    sqlite3_stmt *q = NULL;
    int rc = -1;
    if (pic_cred_seal(nm->key, VERIFIER_AAD, VERIFIER_TEXT, sizeof VERIFIER_TEXT - 1, verifier) != 0) {
        (void)snprintf(err, errcap, "no entropy for a nonce");
        return -1;
    }
    if (sqlite3_prepare_v2(db,
                           insert ? "INSERT INTO picu_credential_key(id, source, kdf, iterations, salt, verifier, created_ms)"
                                    " VALUES(1, ?6, ?1, ?2, ?3, ?4, ?5)"
                                  : "UPDATE picu_credential_key SET source = ?6, kdf = ?1, iterations = ?2, salt = ?3,"
                                    " verifier = ?4 WHERE id = 1",
                           -1, &q, NULL) != SQLITE_OK) {
        (void)snprintf(err, errcap, "the credential store: %s", sqlite3_errmsg(db));
        return -1;
    }
    sqlite3_bind_text(q, 1, nm->iterations ? KDF_NAME : "none", -1, SQLITE_STATIC);
    sqlite3_bind_int64(q, 2, nm->iterations);
    sqlite3_bind_blob(q, 3, nm->salt, nm->iterations ? (int)sizeof nm->salt : 0, SQLITE_STATIC);
    sqlite3_bind_blob(q, 4, verifier, sizeof verifier, SQLITE_STATIC);
    sqlite3_bind_int64(q, 5, cred_now_ms());
    sqlite3_bind_text(q, 6, nm->source, -1, SQLITE_STATIC);
    if (sqlite3_step(q) == SQLITE_DONE && sqlite3_changes(db) == 1) {
        rc = 0;
    } else {
        (void)snprintf(err, errcap, "the credential store: %s", sqlite3_errmsg(db));
    }
    sqlite3_finalize(q);
    return rc;
}

/* Whether the store has its record: 1, 0, or -1. */
static int has_record(sqlite3 *db) {
    sqlite3_stmt *q = NULL;
    int rc = -1, step;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM picu_credential_key WHERE id = 1", -1, &q, NULL) == SQLITE_OK) {
        step = sqlite3_step(q);
        rc = step == SQLITE_ROW ? 1 : step == SQLITE_DONE ? 0 : -1;
    }
    sqlite3_finalize(q);
    return rc;
}

/* Makes the store's master key in WANT (NULL: the platform's choice) and
 * records it. A key kept outside the database is made under the database's
 * write lock, so two processes making a store at once cannot keep one key
 * and record another; a chosen passphrase is asked outside it. 0; 1 when
 * QUIET and it would take a typed passphrase; 2 when another process made
 * the store meanwhile; -1 with err. */
static int create(sqlite3 *db, const char *want, int quiet, char *err, size_t errcap) {
    new_master nm;
    int r, locked = !(want && strcmp(want, "passphrase") == 0);
    if (locked && sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
        (void)snprintf(err, errcap, "the credential store: %s", sqlite3_errmsg(db));
        return -1;
    }
    r = locked ? has_record(db) : 0;
    if (r != 0) {
        (void)sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        if (r < 0) {
            (void)snprintf(err, errcap, "the credential store: %s", sqlite3_errmsg(db));
        }
        return r > 0 ? 2 : -1;
    }
    r = make_key(want, quiet, &nm, err, errcap);
    if (r != 0) {
        if (locked) {
            (void)sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        }
        return r;
    }
    if (write_record(db, &nm, 1, err, errcap) != 0 ||
        (locked && sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK)) {
        if (!err[0]) {
            (void)snprintf(err, errcap, "the credential store: %s", sqlite3_errmsg(db));
        }
        if (locked) {
            (void)sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        }
        if (nm.kept) {
            drop_key(nm.source);
        }
        pic_cred_wipe(&nm, sizeof nm);
        return -1;
    }
    remember(nm.key);
    (void)snprintf(store_source, sizeof store_source, "%s", nm.source);
    typed = 0; /* a passphrase just chosen is not one to offer to stop asking for */
    pic_cred_wipe(&nm, sizeof nm);
    return 0;
}

void pic_cred_offer_register(void (*fn)(void)) { offer_fn = fn; }

int pic_cred_offer_due(void) {
    char *v;
    int due;
    if (!unlocked || !typed || offered || strcmp(store_source, "passphrase") != 0) {
        return 0;
    }
    v = pic_setting("cred.offer");
    due = !(v && strcmp(v, "declined") == 0);
    free(v);
    return due;
}

void pic_cred_offer_answer(int yes) {
    offered = 1;
    if (!yes) {
        (void)pic_setting_set("cred.offer", "declined");
    }
}

const char *pic_cred_source_name(void) { return unlocked ? store_source : ""; }

/* Unlocks the store: 0; 1 when it has no master key yet (CREATE 0); -1 with
 * err. */
static int unlock(int create_if_new, char *err, size_t errcap) {
    sqlite3 *db = pic_userdb(err, errcap);
    sqlite3_stmt *q = NULL;
    unsigned char key[PIC_CRED_KEY], check[sizeof VERIFIER_TEXT - 1];
    int rc = -1, step;
    if (unlocked) {
        return 0;
    }
    if (!db) {
        return -1;
    }
    if (sqlite3_prepare_v2(db, "SELECT kdf, iterations, salt, verifier, source FROM picu_credential_key WHERE id = 1", -1,
                           &q, NULL) != SQLITE_OK) {
        (void)snprintf(err, errcap, "the credential store: %s", sqlite3_errmsg(db));
        return -1;
    }
    step = sqlite3_step(q);
    if (step == SQLITE_DONE) {
        sqlite3_finalize(q);
        if (create_if_new) {
            int r = create(db, NULL, 0, err, errcap);
            return r == 2 ? unlock(0, err, errcap) : r; /* another pic made it first: open that one */
        }
        (void)snprintf(err, errcap, "the credential store has no master key record (picu_credential_key)");
        return 1;
    }
    if (step != SQLITE_ROW) {
        (void)snprintf(err, errcap, "the credential store: %s", sqlite3_errmsg(db));
    } else {
        const char *kdf = (const char *)sqlite3_column_text(q, 0), *source = (const char *)sqlite3_column_text(q, 4);
        long long iterations = sqlite3_column_int64(q, 1);
        int pass = source && strcmp(source, "passphrase") == 0;
        if (!kdf || !source || strlen(source) >= sizeof store_source ||
            (pass ? strcmp(kdf, KDF_NAME) != 0 || iterations < 1 || iterations > 100000000
                  : strcmp(kdf, "none") != 0 || iterations != 0)) {
            (void)snprintf(err, errcap, "the credential store uses a key derivation this pic does not know");
        } else if ((size_t)sqlite3_column_bytes(q, 3) != sizeof check + PIC_CRED_OVERHEAD) {
            (void)snprintf(err, errcap, "the credential store's verifier is damaged");
        } else {
            const unsigned char *salt = sqlite3_column_blob(q, 2), *verifier = sqlite3_column_blob(q, 3);
            int got, how = PIC_SECRET_KEY, from_parent = have_handed;
            if (have_handed) {
                memcpy(key, handed, sizeof key);
                pic_cred_wipe(handed, sizeof handed);
                have_handed = 0;
                got = 0;
            } else {
                got = source_key(source, 0, salt, (size_t)sqlite3_column_bytes(q, 2), (uint32_t)iterations, key, &how, err,
                                 errcap);
            }
            if (got == 0) {
                if (pic_cred_open(key, VERIFIER_AAD, verifier, sizeof check + PIC_CRED_OVERHEAD, check) == 0) {
                    remember(key);
                    (void)snprintf(store_source, sizeof store_source, "%s", source);
                    typed = how == PIC_SECRET_TYPED;
                    rc = 0;
                } else if (from_parent) {
                    (void)snprintf(err, errcap, "the key handed over by the parent pic does not open the credential store");
                } else if (pass) {
                    (void)snprintf(err, errcap, "wrong passphrase for the credential store");
                } else {
                    (void)snprintf(err, errcap, "the key in the %s source does not open the credential store", source);
                }
            }
        }
    }
    sqlite3_finalize(q);
    pic_cred_wipe(key, sizeof key);
    pic_cred_wipe(check, sizeof check);
    if (rc == 0 && offer_fn && pic_cred_offer_due()) {
        offered = 1;
        offer_fn();
    }
    return rc;
}

/* The store's recorded key source into out ("" when it has none): 0, or -1. */
static int recorded_source(char *out, size_t cap) {
    sqlite3 *db = pic_userdb(NULL, 0);
    sqlite3_stmt *q = NULL;
    int rc = -1;
    out[0] = '\0';
    if (db && sqlite3_prepare_v2(db, "SELECT source FROM picu_credential_key WHERE id = 1", -1, &q, NULL) == SQLITE_OK) {
        int step = sqlite3_step(q);
        if (step == SQLITE_ROW && sqlite3_column_text(q, 0)) {
            (void)snprintf(out, cap, "%s", (const char *)sqlite3_column_text(q, 0));
        }
        rc = step == SQLITE_ROW || step == SQLITE_DONE ? 0 : -1;
    }
    sqlite3_finalize(q);
    return rc;
}

int pic_cred_quiet(char *err, size_t errcap) {
    char source[32];
    if (unlocked) {
        return 0;
    }
    if (pass_fd >= 0 || pass_command()) { /* a passphrase that needs no one to type it */
        return pic_cred_prepare(err, errcap);
    }
    if (recorded_source(source, sizeof source) != 0) {
        (void)snprintf(err, errcap, "the credential store cannot be read");
        return -1;
    }
    if (!source[0]) { /* new: the platform's choice, unless that is a passphrase */
        sqlite3 *db = pic_userdb(err, errcap);
        int r = db ? create(db, NULL, 1, err, errcap) : -1;
        return r == 2 ? pic_cred_quiet(err, errcap) : r; /* another pic made it first */
    }
    if (strcmp(source, "passphrase") == 0 && !have_handed) {
        return 1;
    }
    return unlock(0, err, errcap) == 0 ? 0 : -1;
}

/* ---- moving the key: pic auth rekey --------------------------------------- */

/* A sealed row to move: its table, the key column's value and the AAD it is bound to. */
typedef struct {
    int table;
    unsigned char *id;
    int idn;
    char *aad;
    unsigned char *sealed;
    int n;
} sealed_row;

static const struct {
    const char *select, *update, *prefix;
    int hex; /* the AAD names the key column in hex (a blob id) */
} sealed_tables[] = {
    {"SELECT name, sealed FROM picu_credential", "UPDATE picu_credential SET sealed = ?2 WHERE name = ?1", KEY_AAD, 0},
    {"SELECT name, sealed FROM picu_remote_key", "UPDATE picu_remote_key SET sealed = ?2 WHERE name = ?1", "remote-key:", 0},
    {"SELECT id, sealed FROM picu_remote_device", "UPDATE picu_remote_device SET sealed = ?2 WHERE id = ?1", "remote-device:", 1},
    {"SELECT name, sealed FROM picu_mcp_server WHERE sealed IS NOT NULL",
     "UPDATE picu_mcp_server SET sealed = ?2 WHERE name = ?1", "mcp-server:", 0},
    {"SELECT server_key, sealed FROM picu_mcp_oauth",
     "UPDATE picu_mcp_oauth SET sealed = ?2 WHERE server_key = ?1", "mcp-oauth:", 0},
};

static void rows_free(sealed_row *rows, size_t n) {
    for (size_t i = 0; i < n; i++) {
        free(rows[i].id);
        free(rows[i].aad);
        free(rows[i].sealed);
    }
    free(rows);
}

/* Every sealed row, read before any is rewritten. 0, or -1. */
static int rows_load(sqlite3 *db, sealed_row **out, size_t *count) {
    sealed_row *rows = NULL;
    size_t n = 0, cap = 0;
    for (int t = 0; t < (int)(sizeof sealed_tables / sizeof sealed_tables[0]); t++) {
        sqlite3_stmt *q = NULL;
        int step;
        if (sqlite3_prepare_v2(db, sealed_tables[t].select, -1, &q, NULL) != SQLITE_OK) {
            rows_free(rows, n);
            return -1;
        }
        while ((step = sqlite3_step(q)) == SQLITE_ROW) {
            sealed_row *r;
            int idn = sqlite3_column_bytes(q, 0), sn = sqlite3_column_bytes(q, 1);
            if (n == cap) {
                sealed_row *more = realloc(rows, (cap = cap ? cap * 2 : 16) * sizeof *rows);
                if (!more) {
                    break;
                }
                rows = more;
            }
            r = &rows[n];
            memset(r, 0, sizeof *r);
            r->table = t;
            r->idn = idn;
            r->n = sn;
            r->id = malloc((size_t)idn + 1);
            r->sealed = malloc(sn ? (size_t)sn : 1);
            {
                size_t plen = strlen(sealed_tables[t].prefix);
                size_t acap = plen + (sealed_tables[t].hex ? (size_t)idn * 2 : (size_t)idn) + 1;
                r->aad = malloc(acap);
                if (!r->id || !r->sealed || !r->aad) {
                    free(r->id);
                    free(r->aad);
                    free(r->sealed);
                    break;
                }
                n++;
                memcpy(r->id, sqlite3_column_blob(q, 0), (size_t)idn);
                r->id[idn] = '\0';
                memcpy(r->sealed, sqlite3_column_blob(q, 1), (size_t)sn);
                if (sealed_tables[t].hex) {
                    size_t k = (size_t)snprintf(r->aad, acap, "%s", sealed_tables[t].prefix);
                    for (int i = 0; i < idn && k + 2 < acap; i++) {
                        k += (size_t)snprintf(r->aad + k, acap - k, "%02x", r->id[i]);
                    }
                } else {
                    (void)snprintf(r->aad, acap, "%s%s", sealed_tables[t].prefix, (const char *)r->id);
                }
            }
        }
        sqlite3_finalize(q);
        if (step != SQLITE_DONE) {
            rows_free(rows, n);
            return -1;
        }
    }
    *out = rows;
    *count = n;
    return 0;
}

/* Reseals every row from the master key to KEY. *SKIPPED counts rows that
 * did not open under the master key either (left as they are). 0, or -1. */
static int reseal(sqlite3 *db, const unsigned char key[PIC_CRED_KEY], int *skipped, char *err, size_t errcap) {
    sealed_row *rows = NULL;
    size_t n = 0;
    int rc = 0;
    if (rows_load(db, &rows, &n) != 0) {
        (void)snprintf(err, errcap, "the credential store: %s", sqlite3_errmsg(db));
        return -1;
    }
    no_core();
    for (size_t i = 0; i < n && rc == 0; i++) {
        sealed_row *r = &rows[i];
        size_t len = r->n >= PIC_CRED_OVERHEAD ? (size_t)r->n - PIC_CRED_OVERHEAD : 0;
        unsigned char *plain = malloc(len ? len : 1), *box = malloc((size_t)r->n ? (size_t)r->n : 1);
        sqlite3_stmt *q = NULL;
        if (!plain || !box) {
            (void)snprintf(err, errcap, "out of memory");
            rc = -1;
        } else if (r->n < PIC_CRED_OVERHEAD || pic_cred_open(master, r->aad, r->sealed, (size_t)r->n, plain) != 0) {
            ++*skipped;
        } else if (pic_cred_seal(key, r->aad, plain, len, box) != 0) {
            (void)snprintf(err, errcap, "no entropy for a nonce");
            rc = -1;
        } else if (sqlite3_prepare_v2(db, sealed_tables[r->table].update, -1, &q, NULL) != SQLITE_OK) {
            (void)snprintf(err, errcap, "the credential store: %s", sqlite3_errmsg(db));
            rc = -1;
        } else {
            if (sealed_tables[r->table].hex) {
                sqlite3_bind_blob(q, 1, r->id, r->idn, SQLITE_STATIC);
            } else {
                sqlite3_bind_text(q, 1, (const char *)r->id, r->idn, SQLITE_STATIC);
            }
            sqlite3_bind_blob(q, 2, box, r->n, SQLITE_STATIC);
            if (sqlite3_step(q) != SQLITE_DONE) {
                (void)snprintf(err, errcap, "the credential store: %s", sqlite3_errmsg(db));
                rc = -1;
            }
        }
        sqlite3_finalize(q);
        if (plain) {
            pic_cred_wipe(plain, len);
        }
        free(plain);
        free(box);
    }
    rows_free(rows, n);
    return rc;
}

/* Inside the rekey's transaction: the record's verifier still opens under the
 * key this process holds (no other pic moved the key since it unlocked). 0, or -1 with err. */
static int still_ours(sqlite3 *db, char *err, size_t errcap) {
    sqlite3_stmt *q = NULL;
    unsigned char check[sizeof VERIFIER_TEXT - 1];
    int rc = -1;
    if (sqlite3_prepare_v2(db, "SELECT verifier FROM picu_credential_key WHERE id = 1", -1, &q, NULL) == SQLITE_OK &&
        sqlite3_step(q) == SQLITE_ROW && (size_t)sqlite3_column_bytes(q, 0) == sizeof check + PIC_CRED_OVERHEAD &&
        pic_cred_open(master, VERIFIER_AAD, sqlite3_column_blob(q, 0), sizeof check + PIC_CRED_OVERHEAD, check) == 0) {
        rc = 0;
    } else {
        (void)snprintf(err, errcap, "another pic moved the credential store's key just now: run this again");
    }
    sqlite3_finalize(q);
    pic_cred_wipe(check, sizeof check);
    return rc;
}

int pic_cred_rekey(const char *target, char *source, size_t scap, int *skipped, char *err, size_t errcap) {
    sqlite3 *db = pic_userdb(err, errcap);
    new_master nm;
    char old[sizeof store_source];
    int rc, made = 0, pass;
    *skipped = 0;
    if (!db) {
        return -1;
    }
    if (!unlocked) {
        rc = unlock(0, err, errcap);
        if (rc == 1) { /* a new store is made in the source asked for */
            int r = create(db, target ? target : "", 0, err, errcap);
            if (r == 2) {
                (void)snprintf(err, errcap, "another pic made the credential store just now: run this again");
            }
            if (r != 0) {
                return -1;
            }
            (void)snprintf(source, scap, "%s", store_source);
            return 0;
        }
        if (rc != 0) {
            return -1;
        }
    }
    if (target && strcmp(target, store_source) == 0 && strcmp(target, "passphrase") != 0) {
        (void)snprintf(source, scap, "%s", store_source);
        return 2;
    }
    /* A passphrase is asked before the write lock is taken; a key kept outside the database is
     * made under it, so two rekeys at once cannot leave the keychain holding the loser's key. */
    pass = target && strcmp(target, "passphrase") == 0;
    if (pass && make_key(target, 0, &nm, err, errcap) != 0) {
        return -1;
    }
    (void)snprintf(old, sizeof old, "%s", store_source);
    if (sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
        (void)snprintf(err, errcap, "the credential store: %s", sqlite3_errmsg(db));
        if (pass) {
            pic_cred_wipe(&nm, sizeof nm);
        }
        return -1;
    }
    rc = still_ours(db, err, errcap);
    if (rc == 0 && !pass) {
        made = make_key(target ? target : "", 0, &nm, err, errcap) == 0; /* "": a key the platform keeps, its choice */
        rc = made ? 0 : -1;
        if (!made) {
            (void)sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
            return -1;
        }
    } else if (rc != 0) {
        (void)sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        if (pass) {
            pic_cred_wipe(&nm, sizeof nm);
        }
        return -1;
    }
    if (reseal(db, nm.key, skipped, err, errcap) != 0 || write_record(db, &nm, 0, err, errcap) != 0 ||
        sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
        if (!err[0]) {
            (void)snprintf(err, errcap, "the credential store: %s", sqlite3_errmsg(db));
        }
        (void)sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        rc = -1;
    }
    if (rc != 0) {
        if (nm.kept && strcmp(nm.source, old) != 0) {
            drop_key(nm.source);
        }
        pic_cred_wipe(&nm, sizeof nm);
        return -1;
    }
    remember(nm.key);
    (void)snprintf(store_source, sizeof store_source, "%s", nm.source);
    typed = 0;
    if (strcmp(old, nm.source) != 0) {
        drop_key(old);
    }
    (void)snprintf(source, scap, "%s", nm.source);
    pic_cred_wipe(&nm, sizeof nm);
    return 0;
}

int pic_cred_state(void) {
    sqlite3 *db;
    sqlite3_stmt *q = NULL;
    int has = 0;
    if (unlocked) {
        return PIC_CRED_OPEN;
    }
    if ((db = pic_userdb(NULL, 0)) &&
        sqlite3_prepare_v2(db, "SELECT 1 FROM picu_credential_key WHERE id = 1", -1, &q, NULL) == SQLITE_OK) {
        has = sqlite3_step(q) == SQLITE_ROW;
    }
    sqlite3_finalize(q);
    return has ? PIC_CRED_LOCKED : PIC_CRED_NEW;
}

int pic_cred_prepare(char *err, size_t errcap) { return unlock(1, err, errcap); }

int pic_cred_unlock(char *err, size_t errcap) {
    int rc = unlock(0, err, errcap);
    if (rc == 1) {
        (void)snprintf(err, errcap, "no key is stored yet: run `pic login PROVIDER`");
        return -1;
    }
    return rc;
}

int pic_cred_unlock_with(const char *pass, size_t n, int *created, char *err, size_t errcap) {
    int fresh = pic_cred_state() == PIC_CRED_NEW, rc;
    *created = 0;
    if (unlocked) {
        return 0;
    }
    if (n == 0 || n > SECRET_CAP) {
        (void)snprintf(err, errcap, "the passphrase is empty or longer than %d bytes", SECRET_CAP);
        return -1;
    }
    given = pass;
    given_n = n;
    rc = unlock(1, err, errcap);
    given = NULL;
    given_n = 0;
    *created = rc == 0 && fresh;
    return rc == 0 ? 0 : -1;
}

int pic_cred_reset(char *err, size_t errcap) {
    sqlite3 *db = pic_userdb(err, errcap);
    char source[32] = "";
    if (!db) {
        return -1;
    }
    (void)recorded_source(source, sizeof source); /* the key kept outside the database goes too */
    /* Every row sealed under the master key goes with it: nothing could open them again. The
     * health of stored rows and the choice of a stored key go too; a variable's stay. */
    if (sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
        (void)snprintf(err, errcap, "the credential store: %s", sqlite3_errmsg(db));
        return -1;
    }
    if (sqlite3_exec(db,
                     "PRAGMA secure_delete = ON;"
                     "DELETE FROM picu_credential;"
                     "DELETE FROM picu_credential_health WHERE name NOT LIKE 'env:%';"
                     "DELETE FROM picu_setting WHERE key LIKE 'activeKey:%' AND value NOT IN ('env', 'file');"
                     "DELETE FROM picu_setting WHERE key = 'cred.offer';"
                     "DELETE FROM picu_remote_key;"
                     "DELETE FROM picu_remote_device;"
                     "UPDATE picu_mcp_server SET sealed = NULL WHERE sealed IS NOT NULL;"
                     "DELETE FROM picu_mcp_oauth;"
                     "PRAGMA secure_delete = OFF;",
                     NULL, NULL, NULL) != SQLITE_OK) {
        (void)snprintf(err, errcap, "the credential store: %s", sqlite3_errmsg(db));
        (void)sqlite3_exec(db, "ROLLBACK; PRAGMA secure_delete = OFF;", NULL, NULL, NULL);
        return -1;
    }
    if (sqlite3_exec(db, "DELETE FROM picu_credential_key; COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
        (void)snprintf(err, errcap, "the credential store: %s", sqlite3_errmsg(db));
        (void)sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        return -1;
    }
    if (source[0]) {
        drop_key(source);
    }
    wipe_all();
    return 0;
}

int pic_cred_box(const char *aad, const void *pt, size_t n, unsigned char *out, char *err, size_t errcap) {
    if (!unlocked) {
        (void)snprintf(err, errcap, "the credential store is locked");
        return -1;
    }
    if (pic_cred_seal(master, aad, pt, n, out) != 0) {
        (void)snprintf(err, errcap, "no entropy for a nonce");
        return -1;
    }
    return 0;
}

int pic_cred_unbox(const char *aad, const unsigned char *in, size_t n, void *pt, char *err, size_t errcap) {
    if (!unlocked) {
        (void)snprintf(err, errcap, "the credential store is locked");
        return -1;
    }
    if (n < PIC_CRED_OVERHEAD || pic_cred_open(master, aad, in, n, pt) != 0) {
        (void)snprintf(err, errcap, "a sealed row does not open under the store's key");
        return -1;
    }
    return 0;
}

/* ---- rows ---------------------------------------------------------------- */

/* VALUE is 1 to CAP - 1 bytes, each one that can go in a header. 0, or -1
 * with err (never the value). */
static int header_safe(const char *what, const char *key, size_t cap, char *err, size_t errcap) {
    size_t n = strlen(key);
    if (n == 0) {
        (void)snprintf(err, errcap, "%s is empty", what);
        return -1;
    }
    if (n >= cap) {
        (void)snprintf(err, errcap, "%s is longer than %zu bytes", what, cap - 1);
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        if (key[i] == ' ' || key[i] == '\t' || key[i] == '\r' || key[i] == '\n') {
            (void)snprintf(err, errcap, "%s has a space or line break in the middle", what);
            return -1;
        }
        if ((unsigned char)key[i] < 0x21 || (unsigned char)key[i] > 0x7e) {
            (void)snprintf(err, errcap, "%s has a character that cannot go in a header", what);
            return -1;
        }
    }
    return 0;
}

size_t pic_cred_trim(const char *in, char *out, size_t cap) {
    size_t n = strlen(in);
    while (n && (*in == ' ' || *in == '\t' || *in == '\r' || *in == '\n')) {
        in++;
        n--;
    }
    while (n && (in[n - 1] == ' ' || in[n - 1] == '\t' || in[n - 1] == '\r' || in[n - 1] == '\n')) {
        n--;
    }
    if (n >= cap) {
        n = cap - 1;
    }
    memmove(out, in, n);
    out[n] = '\0';
    return n;
}

int pic_cred_check(const char *what, const char *key, char *err, size_t errcap) {
    return header_safe(what, key, PIC_CRED_KEY_CAP, err, errcap);
}

int pic_cred_shape(const char *what, const char *key, char *err, size_t errcap) {
    struct stat sb;
    int url = strncmp(key, "http://", 7) == 0 || strncmp(key, "https://", 8) == 0;
    int path = strncmp(key, "~/", 2) == 0 || strncmp(key, "./", 2) == 0 || strncmp(key, "../", 3) == 0 ||
               (key[0] == '/' && stat(key, &sb) == 0); /* a key may start with a '/': only a file that exists is a path */
    if (url || path) {
        (void)snprintf(err, errcap, "%s looks like %s, not an API key", what, url ? "a web address" : "a file path");
        return -1;
    }
    return 0;
}

int pic_cred_keyshaped(const char *text) {
    static const char *const prefix[] = {"sk-", "sk_", "gsk_", "xai-", "AIza", "pplx-", "csk-", "fw_", "hf_", "ghp_",
                                         "github_pat_", "nvapi-", "r8_", "tgp_"};
    char t[PIC_CRED_KEY_CAP + 1];
    size_t n = pic_cred_trim(text, t, sizeof t);
    int shaped = 0;
    if (n >= 20 && n < PIC_CRED_KEY_CAP && strpbrk(t, " \t\r\n") == NULL) {
        for (size_t i = 0; i < sizeof prefix / sizeof *prefix && !shaped; i++) {
            shaped = strncmp(t, prefix[i], strlen(prefix[i])) == 0;
        }
    }
    pic_cred_wipe(t, sizeof t);
    return shaped;
}

/* A row's kind as one of the static names. */
static const char *cred_kind_of(const char *k) {
    return k && strcmp(k, "oauth") == 0 ? "oauth" : k && strcmp(k, "command") == 0 ? "command" : "api_key";
}

/* The kind of PROVIDER's stored row ("api_key", "oauth" or "command"), or NULL. */
static const char *stored_kind(const char *provider) {
    sqlite3 *db = pic_userdb(NULL, 0);
    sqlite3_stmt *q = NULL;
    const char *kind = NULL;
    if (db && sqlite3_prepare_v2(db, "SELECT kind FROM picu_credential WHERE name = ?1", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, provider, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            kind = cred_kind_of((const char *)sqlite3_column_text(q, 0));
        }
    }
    sqlite3_finalize(q);
    return kind;
}

int pic_cred_stored(const char *provider) { return stored_kind(provider) != NULL; }

/* Seals N bytes of PLAIN for PROVIDER into its row as KIND: a new row
 * (FRESH: created now, never used), or the sealed value alone replaced (a
 * refresh keeps the row's dates). The store must be unlocked. 0, or -1. */
static int put_row(const char *provider, const char *kind, const char *plain, size_t n, int fresh, char *err,
                   size_t errcap) {
    sqlite3 *db = pic_userdb(err, errcap);
    sqlite3_stmt *q = NULL;
    char aad[sizeof KEY_AAD + PIC_CRED_NAME_CAP];
    unsigned char *box;
    int rc = -1;
    if (!db) {
        return -1;
    }
    if (!(box = malloc(n + PIC_CRED_OVERHEAD))) {
        (void)snprintf(err, errcap, "out of memory");
        return -1;
    }
    no_core();
    key_aad(provider, aad, sizeof aad);
    if (pic_cred_seal(master, aad, plain, n, box) != 0) {
        (void)snprintf(err, errcap, "no entropy for a nonce");
    } else if (sqlite3_prepare_v2(db,
                                  fresh ? "INSERT INTO picu_credential(name, kind, sealed, created_ms) VALUES(?1, ?4, ?2, ?3)"
                                          " ON CONFLICT(name) DO UPDATE SET kind = excluded.kind, sealed = excluded.sealed,"
                                          " created_ms = excluded.created_ms, used_ms = NULL"
                                        : "UPDATE picu_credential SET sealed = ?2, used_ms = ?3 WHERE name = ?1 AND kind = ?4",
                                  -1, &q, NULL) != SQLITE_OK) {
        (void)snprintf(err, errcap, "the credential store: %s", sqlite3_errmsg(db));
    } else {
        sqlite3_bind_text(q, 1, provider, -1, SQLITE_STATIC);
        sqlite3_bind_blob(q, 2, box, (int)(n + PIC_CRED_OVERHEAD), SQLITE_STATIC);
        sqlite3_bind_int64(q, 3, cred_now_ms());
        sqlite3_bind_text(q, 4, kind, -1, SQLITE_STATIC);
        if (sqlite3_step(q) != SQLITE_DONE) {
            (void)snprintf(err, errcap, "the credential store: %s", sqlite3_errmsg(db));
        } else if (!fresh && sqlite3_changes(db) != 1) {
            (void)snprintf(err, errcap, "the sign-in for %s was removed while it was refreshed", provider);
        } else {
            rc = 0;
        }
    }
    sqlite3_finalize(q);
    free(box);
    return rc;
}

int pic_cred_login(const char *provider, const char *key, char *err, size_t errcap) {
    return pic_cred_login_as(provider, NULL, key, err, errcap);
}

/* The provider and label of row NAME ("p" or "p:label"). */
static void cred_row_parts(const char *name, char *provider, size_t pcap, char *label, size_t lcap) {
    const char *colon = strchr(name, ':');
    (void)snprintf(provider, pcap, "%.*s", colon ? (int)(colon - name) : (int)strlen(name), name);
    (void)snprintf(label, lcap, "%s", colon ? colon + 1 : "default");
}

/* ---- what pic records of a key besides its health (picu_credential_meta) ---- */

static void cred_meta_forget(const char *name) {
    sqlite3 *db = pic_userdb(NULL, 0);
    sqlite3_stmt *q = NULL;
    if (db && sqlite3_prepare_v2(db, "DELETE FROM picu_credential_meta WHERE name = ?1", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        (void)sqlite3_step(q);
    }
    sqlite3_finalize(q);
}

int pic_cred_expiry_set(const char *name, long long ms, const char *source) {
    sqlite3 *db = pic_userdb(NULL, 0);
    sqlite3_stmt *q = NULL;
    int rc = -1;
    if (!name || !*name) {
        return -1;
    }
    if (db && sqlite3_prepare_v2(db,
                                 "INSERT INTO picu_credential_meta(name, expires_ms, expiry_source) VALUES(?1, nullif(?2, 0),"
                                 " CASE WHEN ?2 = 0 THEN NULL ELSE ?3 END) ON CONFLICT(name) DO UPDATE SET"
                                 " expires_ms = excluded.expires_ms, expiry_source = excluded.expiry_source",
                                 -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        sqlite3_bind_int64(q, 2, ms);
        sqlite3_bind_text(q, 3, source && strcmp(source, "provider") == 0 ? "provider" : "recorded", -1, SQLITE_STATIC);
        rc = sqlite3_step(q) == SQLITE_DONE ? 0 : -1;
    }
    sqlite3_finalize(q);
    return rc;
}

int pic_cred_expiry_of(const char *name, long long *ms, char *source, size_t cap, long long *rotated) {
    sqlite3 *db = pic_userdb(NULL, 0);
    sqlite3_stmt *q = NULL;
    int found = 0;
    *ms = 0;
    if (cap) {
        source[0] = '\0';
    }
    if (rotated) {
        *rotated = 0;
    }
    if (db && name && sqlite3_prepare_v2(db, "SELECT coalesce(expires_ms, 0), coalesce(expiry_source, ''), coalesce(rotated_ms, 0)"
                                             " FROM picu_credential_meta WHERE name = ?1",
                                         -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            *ms = sqlite3_column_int64(q, 0);
            if (cap) {
                (void)snprintf(source, cap, "%s", (const char *)sqlite3_column_text(q, 1));
            }
            if (rotated) {
                *rotated = sqlite3_column_int64(q, 2);
            }
            found = *ms > 0;
        }
    }
    sqlite3_finalize(q);
    return found;
}

/* Days from 1970-01-01 to Y-M-D (proleptic Gregorian). */
static long long days_from_civil(long long y, unsigned m, unsigned d) {
    long long era;
    unsigned yoe, doy, doe;
    y -= m <= 2;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = (unsigned)(y - era * 400);
    doy = (153 * (m + (m > 2 ? (unsigned)-3 : 9)) + 2) / 5 + d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long long)doe - 719468;
}

int pic_cred_expiry_parse(const char *when, long long now_ms, long long *ms) {
    int y, mo, d, h = 0, mi = 0, sec = 0, n = 0;
    char *end = NULL;
    if (!when || !*when) {
        return -1;
    }
    if (strcmp(when, "never") == 0) {
        *ms = 0;
        return 0;
    }
    if (when[strlen(when) - 1] == 'd') {
        long v = strtol(when, &end, 10);
        if (end && *end == 'd' && end[1] == '\0' && v > 0 && v <= 36500) {
            *ms = now_ms + (long long)v * 86400000LL;
            return 0;
        }
        return -1;
    }
    if (sscanf(when, "%4d-%2d-%2d%n", &y, &mo, &d, &n) != 3 || mo < 1 || mo > 12 || d < 1 || d > 31) {
        return -1;
    }
    if (when[n] == '\0') {
        *ms = (days_from_civil(y, (unsigned)mo, (unsigned)d) + 1) * 86400000LL - 1000; /* the end of that day */
        return 0;
    }
    if ((when[n] != 'T' && when[n] != ' ') || sscanf(when + n + 1, "%2d:%2d:%2d", &h, &mi, &sec) != 3) {
        return -1;
    }
    *ms = (days_from_civil(y, (unsigned)mo, (unsigned)d) * 86400LL + h * 3600LL + mi * 60LL + sec) * 1000LL;
    { /* an offset after the seconds (Z, +02:00); fractions are dropped */
        const char *z = when + n + 9;
        while (*z == '.' || (*z >= '0' && *z <= '9')) {
            z++;
        }
        if (*z == '+' || *z == '-') {
            int oh = 0, om = 0;
            if (sscanf(z + 1, "%2d:%2d", &oh, &om) >= 1) {
                *ms -= (*z == '+' ? 1 : -1) * (oh * 3600LL + om * 60LL) * 1000LL;
            }
        }
    }
    return 0;
}

int pic_cred_budget_set(const char *name, double amount, const char *period) {
    sqlite3 *db = pic_userdb(NULL, 0);
    sqlite3_stmt *q = NULL;
    const char *p = period && strcmp(period, "total") == 0 ? "total" : "monthly";
    int rc = -1;
    if (!name || !*name || !isfinite(amount) || amount < 0.0) {
        return -1;
    }
    if (db && sqlite3_prepare_v2(db,
                                 "INSERT INTO picu_credential_meta(name, budget_amount, budget_period)"
                                 " VALUES(?1, CASE WHEN ?2 > 0 THEN ?2 ELSE NULL END,"
                                 "  CASE WHEN ?2 > 0 THEN ?3 ELSE NULL END)"
                                 " ON CONFLICT(name) DO UPDATE SET"
                                 " budget_amount = excluded.budget_amount,"
                                 " budget_period = excluded.budget_period",
                                 -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        sqlite3_bind_double(q, 2, amount);
        sqlite3_bind_text(q, 3, p, -1, SQLITE_STATIC);
        rc = sqlite3_step(q) == SQLITE_DONE ? 0 : -1;
    }
    sqlite3_finalize(q);
    return rc;
}

int pic_cred_budget_of(const char *name, double *amount, char *period, size_t cap) {
    sqlite3 *db = pic_userdb(NULL, 0);
    sqlite3_stmt *q = NULL;
    int found = 0;
    if (amount) {
        *amount = 0.0;
    }
    if (period && cap) {
        period[0] = '\0';
    }
    if (db && name &&
        sqlite3_prepare_v2(db, "SELECT budget_amount, coalesce(budget_period, 'monthly') FROM picu_credential_meta WHERE name = ?1",
                           -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_type(q, 0) != SQLITE_NULL) {
            double v = sqlite3_column_double(q, 0);
            if (isfinite(v) && v > 0.0) {
                if (amount) {
                    *amount = v;
                }
                if (period && cap) {
                    const char *raw = (const char *)sqlite3_column_text(q, 1);
                    (void)snprintf(period, cap, "%s", raw && strcmp(raw, "total") == 0 ? "total" : "monthly");
                }
                found = 1;
            }
        }
    }
    sqlite3_finalize(q);
    return found;
}

int pic_cred_budget_parse(const char *spec, double *amount, char *period, size_t period_cap) {
    char *end = NULL;
    double v;
    const char *p = spec, *per = "monthly";
    if (!spec || !amount) {
        return -1;
    }
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    if (!*p) {
        return -1;
    }
    if (strcasecmp(p, "none") == 0 || strcasecmp(p, "off") == 0 || strcasecmp(p, "clear") == 0) {
        *amount = 0.0;
        if (period && period_cap) {
            (void)snprintf(period, period_cap, "monthly");
        }
        return 0;
    }
    if (*p == '$') {
        p++;
    }
    if (!isdigit((unsigned char)*p) && *p != '.') {
        return -1;
    }
    errno = 0;
    v = strtod(p, &end);
    if (errno || end == p || !isfinite(v) || v < 0.0 || v > 1e9) {
        return -1;
    }
    while (*end && isspace((unsigned char)*end)) {
        end++;
    }
    if (*end) {
        if (*end == '/') {
            end++;
        }
        if (strcasecmp(end, "mo") == 0 || strcasecmp(end, "month") == 0 || strcasecmp(end, "monthly") == 0) {
            per = "monthly";
        } else if (strcasecmp(end, "total") == 0 || strcasecmp(end, "all") == 0) {
            per = "total";
        } else {
            return -1;
        }
    }
    *amount = v;
    if (period && period_cap) {
        (void)snprintf(period, period_cap, "%s", per);
    }
    return 0;
}

static int spend_add(pic_cred_spend **arr, int *n, int *cap, const char *name, double c30, double cmo, double ctot,
                     long long t7, long long t30, long long ttot) {
    if (!name || !*name) {
        return 0;
    }
    for (int i = 0; i < *n; i++) {
        if (strcmp((*arr)[i].name, name) == 0) {
            (*arr)[i].cost_30d += c30;
            (*arr)[i].cost_month += cmo;
            (*arr)[i].cost_total += ctot;
            (*arr)[i].turns_7d += t7;
            (*arr)[i].turns_30d += t30;
            (*arr)[i].turns_total += ttot;
            return 0;
        }
    }
    if (*n == *cap) {
        int ncap = *cap ? *cap * 2 : 16;
        pic_cred_spend *g = realloc(*arr, (size_t)ncap * sizeof *g);
        if (!g) {
            return -1;
        }
        *arr = g;
        *cap = ncap;
    }
    memset(&(*arr)[*n], 0, sizeof (*arr)[*n]);
    (void)snprintf((*arr)[*n].name, sizeof (*arr)[*n].name, "%s", name);
    (*arr)[*n].cost_30d = c30;
    (*arr)[*n].cost_month = cmo;
    (*arr)[*n].cost_total = ctot;
    (*arr)[*n].turns_7d = t7;
    (*arr)[*n].turns_30d = t30;
    (*arr)[*n].turns_total = ttot;
    (*n)++;
    return 0;
}

int pic_cred_spend_all(long long now_ms, pic_cred_spend **out) {
    sqlite3 *u = pic_userdb(NULL, 0);
    sqlite3_stmt *q = NULL;
    pic_cred_spend *arr = NULL;
    int n = 0, cap = 0;
    long long since_7d = now_ms > 7LL * 86400000LL ? now_ms - 7LL * 86400000LL : 0;
    long long since_30d = now_ms > 30LL * 86400000LL ? now_ms - 30LL * 86400000LL : 0;
    long long since_month = 0;
    time_t t = (time_t)(now_ms / 1000);
    struct tm tm;
    *out = NULL;
    if (gmtime_r(&t, &tm)) {
        since_month = days_from_civil((long long)tm.tm_year + 1900, (unsigned)(tm.tm_mon + 1), 1) * 86400000LL;
    }
    if (!u || sqlite3_prepare_v2(u, "SELECT DISTINCT journal FROM picu_workspace ORDER BY last_used_ms DESC", -1, &q, NULL) !=
                  SQLITE_OK) {
        return -1;
    }
    while (sqlite3_step(q) == SQLITE_ROW) {
        const char *path = (const char *)sqlite3_column_text(q, 0);
        sqlite3 *db = NULL;
        sqlite3_stmt *sq = NULL;
        if (!path || access(path, R_OK) != 0 ||
            sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, pic_platform_get()->vfs) != SQLITE_OK) {
            sqlite3_close(db);
            continue;
        }
        sqlite3_busy_timeout(db, 500);
        if (sqlite3_prepare_v2(
                db,
                "SELECT g.credential,"
                " sum(CASE WHEN coalesce(e.created_ms,"
                "   (SELECT max(x.created_ms) FROM pic_entry x WHERE x.submission_id = g.submission_id), 0) >= ?1"
                "  THEN CASE WHEN json_valid(g.usage) THEN coalesce(json_extract(g.usage, '$.pic_cost.total'), 0) ELSE 0 END ELSE 0 END),"
                " sum(CASE WHEN coalesce(e.created_ms,"
                "   (SELECT max(x.created_ms) FROM pic_entry x WHERE x.submission_id = g.submission_id), 0) >= ?2"
                "  THEN CASE WHEN json_valid(g.usage) THEN coalesce(json_extract(g.usage, '$.pic_cost.total'), 0) ELSE 0 END ELSE 0 END),"
                " sum(CASE WHEN json_valid(g.usage) THEN coalesce(json_extract(g.usage, '$.pic_cost.total'), 0) ELSE 0 END),"
                " sum(CASE WHEN coalesce(e.created_ms,"
                "   (SELECT max(x.created_ms) FROM pic_entry x WHERE x.submission_id = g.submission_id), 0) >= ?3 THEN 1 ELSE 0 END),"
                " sum(CASE WHEN coalesce(e.created_ms,"
                "   (SELECT max(x.created_ms) FROM pic_entry x WHERE x.submission_id = g.submission_id), 0) >= ?1 THEN 1 ELSE 0 END),"
                " count(*)"
                " FROM pic_generation g LEFT JOIN pic_entry e ON e.seq = g.entry_seq"
                " WHERE g.state = 'done' AND g.credential IS NOT NULL AND g.credential != ''"
                " GROUP BY g.credential",
                -1, &sq, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(sq, 1, since_30d);
            sqlite3_bind_int64(sq, 2, since_month);
            sqlite3_bind_int64(sq, 3, since_7d);
            while (sqlite3_step(sq) == SQLITE_ROW) {
                const char *cname = (const char *)sqlite3_column_text(sq, 0);
                if (spend_add(&arr, &n, &cap, cname, sqlite3_column_double(sq, 1), sqlite3_column_double(sq, 2),
                              sqlite3_column_double(sq, 3), sqlite3_column_int64(sq, 4), sqlite3_column_int64(sq, 5),
                              sqlite3_column_int64(sq, 6)) != 0) {
                    break;
                }
            }
            sqlite3_finalize(sq);
        }
        sqlite3_close(db);
    }
    sqlite3_finalize(q);
    *out = arr;
    return n;
}

const pic_cred_spend *pic_cred_spend_find(const pic_cred_spend *arr, int n, const char *name) {
    if (!arr || !name || !*name) {
        return NULL;
    }
    for (int i = 0; i < n; i++) {
        if (strcmp(arr[i].name, name) == 0) {
            return &arr[i];
        }
    }
    return NULL;
}

static void cred_health_forget(const char *name) {
    sqlite3 *db = pic_userdb(NULL, 0);
    sqlite3_stmt *q = NULL;
    if (db && sqlite3_prepare_v2(db, "DELETE FROM picu_credential_health WHERE name = ?1", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        (void)sqlite3_step(q);
    }
    sqlite3_finalize(q);
}

int pic_cred_logout(const char *provider) {
    sqlite3 *db = pic_userdb(NULL, 0);
    sqlite3_stmt *q = NULL;
    int rc = -1;
    if (db && sqlite3_prepare_v2(db, "DELETE FROM picu_credential WHERE name = ?1", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, provider, -1, SQLITE_STATIC);
        rc = sqlite3_step(q) == SQLITE_DONE ? sqlite3_changes(db) > 0 : -1;
    }
    sqlite3_finalize(q);
    if (rc == 1) { /* its health and, when it was the active one, the choice go with it */
        char prov[128], label[PIC_CRED_LABEL_CAP], setting[160], *v;
        cred_row_parts(provider, prov, sizeof prov, label, sizeof label);
        cred_health_forget(provider);
        cred_meta_forget(provider);
        (void)snprintf(setting, sizeof setting, "activeKey:%s", prov);
        if ((v = pic_setting(setting)) && strcmp(v, label) == 0) {
            (void)pic_setting_set(setting, NULL);
        }
        free(v);
    }
    return rc;
}

int pic_cred_each(int (*fn)(void *ctx, const char *name, const char *kind, long long created_ms, long long used_ms),
                  void *ctx) {
    sqlite3 *db = pic_userdb(NULL, 0);
    sqlite3_stmt *q = NULL;
    if (!db || sqlite3_prepare_v2(db, "SELECT name, kind, created_ms, coalesce(used_ms, 0) FROM picu_credential"
                                      " WHERE substr(name, 1, 1) != '_'"
                                      " ORDER BY created_ms, name",
                                  -1, &q, NULL) != SQLITE_OK) {
        return -1;
    }
    while (sqlite3_step(q) == SQLITE_ROW &&
           !fn(ctx, (const char *)sqlite3_column_text(q, 0), (const char *)sqlite3_column_text(q, 1),
               sqlite3_column_int64(q, 2), sqlite3_column_int64(q, 3))) {
    }
    sqlite3_finalize(q);
    return 0;
}

/* PROVIDER's row, unlocked and opened: 0 with *kind and *plain (malloc'd,
 * NUL-terminated, *n bytes; the caller wipes and frees it); 1 when none is
 * stored; -1 with err. */
static int open_row(const char *provider, const char **kind, char **plain, size_t *n, char *err, size_t errcap) {
    sqlite3 *db;
    sqlite3_stmt *q = NULL;
    char aad[sizeof KEY_AAD + PIC_CRED_NAME_CAP];
    int rc = -1, locked;
    *plain = NULL;
    if (!(*kind = stored_kind(provider))) {
        return 1;
    }
    if ((locked = unlock(0, err, errcap)) != 0 || !(db = pic_userdb(err, errcap))) {
        if (locked == 1) { /* rows, but nothing to open them with */
            (void)snprintf(err, errcap,
                           "the credential store has a key for %s but no master key record (picu_credential_key), so it"
                           " cannot be opened: run `pic logout %s`, then `pic login %s`",
                           provider, provider, provider);
        }
        return -1;
    }
    if (sqlite3_prepare_v2(db, "SELECT sealed, kind FROM picu_credential WHERE name = ?1", -1, &q, NULL) != SQLITE_OK) {
        (void)snprintf(err, errcap, "the credential store: %s", sqlite3_errmsg(db));
        return -1;
    }
    sqlite3_bind_text(q, 1, provider, -1, SQLITE_STATIC);
    if (sqlite3_step(q) != SQLITE_ROW) {
        rc = 1;
    } else {
        size_t len = (size_t)sqlite3_column_bytes(q, 0);
        *kind = cred_kind_of((const char *)sqlite3_column_text(q, 1));
        if (len < PIC_CRED_OVERHEAD || len - PIC_CRED_OVERHEAD > PIC_CRED_OAUTH_CAP ||
            !(*plain = malloc(len - PIC_CRED_OVERHEAD + 1))) {
            (void)snprintf(err, errcap, "the stored key for %s is damaged: run `pic login %s` again", provider, provider);
        } else if ((key_aad(provider, aad, sizeof aad), no_core(),
                    pic_cred_open(master, aad, sqlite3_column_blob(q, 0), len, *plain)) != 0) {
            (void)snprintf(err, errcap, "the stored key for %s does not open: run `pic login %s` again", provider,
                           provider);
        } else {
            *n = len - PIC_CRED_OVERHEAD;
            (*plain)[*n] = '\0';
            rc = 0;
        }
        if (rc != 0) {
            free(*plain);
            *plain = NULL;
        }
    }
    sqlite3_finalize(q);
    return rc;
}

static void free_plain(char *plain, size_t n) {
    if (plain) {
        pic_cred_wipe(plain, n);
        free(plain);
    }
}

static void mark_used(const char *provider) {
    sqlite3 *db = pic_userdb(NULL, 0);
    sqlite3_stmt *q = NULL;
    if (db && sqlite3_prepare_v2(db, "UPDATE picu_credential SET used_ms = ?2 WHERE name = ?1", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, provider, -1, SQLITE_STATIC);
        sqlite3_bind_int64(q, 2, cred_now_ms());
        (void)sqlite3_step(q);
    }
    sqlite3_finalize(q);
}

/* ---- subscription sign-in --------------------------------------------------- */

/* A token is refreshed when it expires within this long. */
#define OAUTH_MARGIN_MS 60000
/* How long a process waits for another's refresh to finish. */
#define REFRESH_WAIT_MS 60000

static const pic_cred_oauth_ops *oauth_ops;

void pic_cred_oauth_register(const pic_cred_oauth_ops *ops) { oauth_ops = ops; }

const char *pic_cred_oauth_origin(const char *provider) {
    return oauth_ops && oauth_ops->origin && provider ? oauth_ops->origin(provider) : NULL;
}

const char *pic_cred_oauth_label(const char *provider) {
    return oauth_ops && oauth_ops->label && provider ? oauth_ops->label(provider) : NULL;
}

/* A subscription credential's access token (into access) and expiry; the
 * refresh token must be there too. 0, or -1 when the JSON lacks them. */
static int oauth_fields(const char *json, char *access, size_t cap, long long *expires) {
    sqlite3 *db = pic_userdb(NULL, 0);
    sqlite3_stmt *q = NULL;
    int rc = -1;
    if (db && sqlite3_prepare_v2(db,
                                 "SELECT json_extract(?1, '$.access'), json_extract(?1, '$.expires') WHERE json_valid(?1)"
                                 " AND json_type(?1, '$.access') = 'text' AND json_type(?1, '$.refresh') = 'text'"
                                 " AND json_type(?1, '$.expires') IN ('integer', 'real')",
                                 -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, json, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW && (size_t)sqlite3_column_bytes(q, 0) < cap) {
            memcpy(access, sqlite3_column_text(q, 0), (size_t)sqlite3_column_bytes(q, 0) + 1);
            *expires = sqlite3_column_int64(q, 1);
            rc = 0;
        }
    }
    sqlite3_finalize(q);
    return rc;
}

/* The lock one refresh holds (beside ~/.pic/pic.sqlite), waited for: a
 * handle, or -1 with err. */
static int refresh_lock(char *err, size_t errcap) {
    char path[4096];
    const pic_platform *p = pic_platform_get();
    uint64_t end = p->mono_ns() + (uint64_t)REFRESH_WAIT_MS * 1000000u;
    size_t n;
    if (pic_userdb_path(path, sizeof path) != 0 || (n = strlen(path)) < 7 || n + 16 > sizeof path) {
        (void)snprintf(err, errcap, "no home directory for ~/.pic");
        return -1;
    }
    (void)snprintf(path + n - strlen("pic.sqlite"), sizeof path - n, "credential.lock");
    for (;;) {
        int h = p->lock(path, 0);
        if (h >= 0) {
            return h;
        }
        if (h == -1 || p->mono_ns() >= end) {
            (void)snprintf(err, errcap, h == -1 ? "cannot open %s" : "another pic is still refreshing a sign-in (%s)", path);
            return -1;
        }
        {
            struct timespec ts = {0, 20 * 1000000L};
            (void)nanosleep(&ts, NULL);
        }
    }
}

/* PROVIDER's access token into buf, refreshed under the lock when the stored
 * one is STALE (or, STALE NULL, expires within the margin), unless another
 * process already replaced it. 0, or -1 with err. */
static int refresh_locked(const char *provider, const char *stale, char *buf, size_t cap, char *err, size_t errcap) {
    char *plain = NULL, *fresh = NULL, why[256] = "";
    const char *kind;
    size_t n = 0;
    long long expires = 0;
    int lock = refresh_lock(err, errcap), rc = -1, got;
    if (lock < 0) {
        return -1;
    }
    got = open_row(provider, &kind, &plain, &n, err, errcap);
    if (got == 1 || (got == 0 && strcmp(kind, "oauth") != 0)) {
        (void)snprintf(err, errcap, "no subscription sign-in is stored for %s: run `pic auth login %s`", provider, provider);
    } else if (got == 0 && oauth_fields(plain, buf, cap, &expires) != 0) {
        (void)snprintf(err, errcap, "the stored sign-in for %s is damaged: run `pic auth login %s`", provider, provider);
    } else if (got == 0 && (stale ? strcmp(buf, stale) != 0 : expires - cred_now_ms() > OAUTH_MARGIN_MS)) {
        rc = 0; /* another process refreshed it while this one waited */
    } else if (got == 0 && (!oauth_ops || !oauth_ops->refresh)) {
        (void)snprintf(err, errcap, "this pic cannot refresh the sign-in for %s", provider);
    } else if (got == 0 && oauth_ops->refresh(provider, plain, &fresh, why, sizeof why) != 0) {
        (void)snprintf(err, errcap, "the sign-in for %s could not be refreshed (%s): run `pic auth login %s`", provider, why,
                       provider);
    } else if (got == 0 && (strlen(fresh) > PIC_CRED_OAUTH_CAP || oauth_fields(fresh, buf, cap, &expires) != 0)) {
        (void)snprintf(err, errcap, "the refreshed sign-in for %s is not usable", provider);
    } else if (got == 0) {
        /* The provider may have rotated the refresh token already: losing this write loses the sign-in,
         * so a failed write (a busy database, say) is tried once more. */
        if ((rc = put_row(provider, "oauth", fresh, strlen(fresh), 0, err, errcap)) != 0) {
            struct timespec ts = {0, 200 * 1000000L};
            (void)nanosleep(&ts, NULL);
            rc = put_row(provider, "oauth", fresh, strlen(fresh), 0, err, errcap);
        }
    }
    if (rc == 0 && header_safe("the access token", buf, PIC_CRED_TOKEN_CAP, err, errcap) != 0) {
        rc = -1;
    }
    if (rc != 0) {
        pic_cred_wipe(buf, cap);
    }
    free_plain(plain, n);
    free_plain(fresh, fresh ? strlen(fresh) : 0);
    pic_platform_get()->unlock(lock);
    return rc;
}

int pic_cred_refresh(const char *provider, const char *stale, char *buf, size_t cap, char *err, size_t errcap) {
    int rc = refresh_locked(provider, stale, buf, cap, err, errcap);
    if (rc == 0) {
        mark_used(provider);
    }
    return rc;
}

int pic_cred_oauth_login(const char *provider, int flags, char *err, size_t errcap) {
    const char *kind = NULL;
    char *secret = NULL, access[PIC_CRED_TOKEN_CAP];
    long long expires;
    int rc = -1, lock;
    if (!pic_cred_oauth_label(provider) || !oauth_ops->login) {
        (void)snprintf(err, errcap, "%s has no subscription sign-in", provider ? provider : "this provider");
        return -1;
    }
    /* The passphrase first: a wrong one should not cost a sign-in. */
    if (unlock(1, err, errcap) != 0 || oauth_ops->login(provider, flags, &kind, &secret, err, errcap) != 0) {
        return -1;
    }
    if (strcmp(kind, "api_key") == 0) {
        rc = pic_cred_check("the key", secret, err, errcap) == 0 ? put_row(provider, "api_key", secret, strlen(secret), 1, err, errcap) : -1;
    } else if (strlen(secret) > PIC_CRED_OAUTH_CAP || oauth_fields(secret, access, sizeof access, &expires) != 0) {
        (void)snprintf(err, errcap, "the sign-in for %s returned no usable tokens", provider);
    } else if ((lock = refresh_lock(err, errcap)) >= 0) {
        rc = put_row(provider, "oauth", secret, strlen(secret), 1, err, errcap);
        pic_platform_get()->unlock(lock);
    }
    pic_cred_wipe(access, sizeof access);
    free_plain(secret, strlen(secret));
    return rc;
}

/* PROVIDER's stored credential as a key into buf: an API key as it is, a
 * sign-in's access token (refreshed first near its expiry). 0; 1 none
 * stored; -1 with err. */
static void cred_outside_name(const char *prefix, const char *what, const char *value, char *out, size_t cap);

/* ---- keys from a command: the value, held five minutes ----------------------- */

#define CMD_CACHE 8
#define CMD_FRESH_MS 300000LL
static struct {
    char name[PIC_CRED_NAME_CAP];
    char value[PIC_CRED_KEY_CAP];
    long long at_ms;
} cmd_cache[CMD_CACHE];

static int cmd_slot(const char *name, int make) {
    int oldest = 0;
    for (int i = 0; i < CMD_CACHE; i++) {
        if (strcmp(cmd_cache[i].name, name) == 0) {
            return i;
        }
        if (cmd_cache[i].at_ms < cmd_cache[oldest].at_ms) {
            oldest = i;
        }
    }
    if (!make) {
        return -1;
    }
    pic_cred_wipe(&cmd_cache[oldest], sizeof cmd_cache[oldest]);
    (void)snprintf(cmd_cache[oldest].name, sizeof cmd_cache[oldest].name, "%s", name);
    return oldest;
}

/* After NAME's command printed VALUE: a value whose hash differs from the one recorded is a rotated
 * key, which starts with no health and no expiry. */
static void cmd_note_value(const char *name, const char *value) {
    sqlite3 *db = pic_userdb(NULL, 0);
    sqlite3_stmt *q = NULL;
    char hashed[PIC_CRED_NAME_CAP], was[64] = "";
    const char *hex;
    cred_outside_name("cmd", "v", value, hashed, sizeof hashed);
    hex = strrchr(hashed, ':') ? strrchr(hashed, ':') + 1 : "";
    if (!db || !*hex) {
        return;
    }
    if (sqlite3_prepare_v2(db, "SELECT coalesce(value_hash, '') FROM picu_credential_meta WHERE name = ?1", -1, &q, NULL) ==
        SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            (void)snprintf(was, sizeof was, "%s", (const char *)sqlite3_column_text(q, 0));
        }
    }
    sqlite3_finalize(q);
    q = NULL;
    if (strcmp(was, hex) == 0) {
        return;
    }
    if (was[0]) { /* rotated: what pic knew was of the old value */
        cred_health_forget(name);
    }
    if (sqlite3_prepare_v2(db,
                           "INSERT INTO picu_credential_meta(name, value_hash, rotated_ms) VALUES(?1, ?2, ?3)"
                           " ON CONFLICT(name) DO UPDATE SET value_hash = excluded.value_hash, rotated_ms = excluded.rotated_ms,"
                           " expires_ms = NULL, expiry_source = NULL",
                           -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 2, hex, -1, SQLITE_STATIC);
        if (was[0]) {
            sqlite3_bind_int64(q, 3, cred_now_ms());
        } else {
            sqlite3_bind_null(q, 3);
        }
        (void)sqlite3_step(q);
    }
    sqlite3_finalize(q);
}

/* NAME's key from its COMMAND into buf: the value held, unless FRESH or older than five minutes. */
static int cmd_key(const char *name, const char *command, int fresh, char *buf, size_t cap, char *err, size_t errcap) {
    const pic_platform *pf = pic_platform_get();
    int i = cmd_slot(name, 0);
    char value[PIC_CRED_KEY_CAP], why[300] = "";
    if (!fresh && i >= 0 && cmd_cache[i].value[0] && cred_now_ms() - cmd_cache[i].at_ms < CMD_FRESH_MS) {
        (void)snprintf(buf, cap, "%s", cmd_cache[i].value);
        return 0;
    }
    if (!pf->key_command) {
        (void)snprintf(err, errcap, "the key for %s comes from a command, and this build starts no processes", name);
        return -1;
    }
    if (pf->key_command(command, value, sizeof value, why, sizeof why) != 0) {
        (void)snprintf(err, errcap, "the key for %s: %s", name, why);
        pic_cred_wipe(value, sizeof value);
        return -1;
    }
    if (pic_cred_check("the key command's output", value, err, errcap) != 0) {
        pic_cred_wipe(value, sizeof value);
        return -1;
    }
    cmd_note_value(name, value);
    i = cmd_slot(name, 1);
    (void)snprintf(cmd_cache[i].value, sizeof cmd_cache[i].value, "%s", value);
    cmd_cache[i].at_ms = cred_now_ms();
    (void)snprintf(buf, cap, "%s", value);
    pic_cred_wipe(value, sizeof value);
    return 0;
}

static int stored_key(const char *provider, char *buf, size_t cap, char *err, size_t errcap) {
    char *plain = NULL;
    const char *kind;
    size_t n = 0;
    long long expires = 0;
    int rc = open_row(provider, &kind, &plain, &n, err, errcap);
    if (rc != 0) {
        return rc;
    }
    if (strcmp(kind, "command") == 0) {
        rc = cmd_key(provider, plain, 0, buf, cap, err, errcap);
    } else if (strcmp(kind, "oauth") == 0) {
        if (oauth_fields(plain, buf, cap, &expires) != 0) {
            (void)snprintf(err, errcap, "the stored sign-in for %s is damaged: run `pic auth login %s`", provider, provider);
            rc = -1;
        } else if (expires - cred_now_ms() <= OAUTH_MARGIN_MS) {
            rc = refresh_locked(provider, NULL, buf, cap, err, errcap);
            /* An early refresh that fails (a dropped connection, say) leaves the token it was to
             * replace: while that is still good it serves, and the next request refreshes again. */
            if (rc != 0 && expires > cred_now_ms() && oauth_fields(plain, buf, cap, &expires) == 0) {
                rc = header_safe("the access token", buf, PIC_CRED_TOKEN_CAP, err, errcap) == 0 ? 0 : -1;
            }
        } else {
            rc = header_safe("the access token", buf, PIC_CRED_TOKEN_CAP, err, errcap) == 0 ? 0 : -1;
        }
    } else if (n >= cap) {
        (void)snprintf(err, errcap, "the stored key for %s is damaged: run `pic login %s` again", provider, provider);
        rc = -1;
    } else {
        memcpy(buf, plain, n + 1);
        rc = pic_cred_check("the stored key", buf, err, errcap) == 0 ? 0 : -1;
    }
    free_plain(plain, n);
    if (rc != 0) {
        pic_cred_wipe(buf, cap);
    } else {
        mark_used(provider);
    }
    return rc;
}

int pic_cred_rerun(const char *provider, const char *env, const char *literal, char *buf, size_t cap, char *err,
                   size_t errcap);

/* ---- named keys and which one a request uses ------------------------------ */

/* The labels chosen for this process only (--key, RPC's set_credential), per provider. */
#define CRED_OVERRIDES 16
static struct {
    char provider[PIC_CRED_PROVIDER_CAP], label[PIC_CRED_LABEL_CAP];
} cred_overrides[CRED_OVERRIDES];

int pic_cred_override(const char *provider, const char *label) {
    int free_slot = -1;
    if (!provider) {
        memset(cred_overrides, 0, sizeof cred_overrides);
        return 0;
    }
    for (int i = 0; i < CRED_OVERRIDES; i++) {
        if (strcmp(cred_overrides[i].provider, provider) == 0) {
            free_slot = i;
            break;
        }
        if (free_slot < 0 && !cred_overrides[i].provider[0]) {
            free_slot = i;
        }
    }
    if (strlen(provider) >= PIC_CRED_PROVIDER_CAP || (label && strlen(label) >= PIC_CRED_LABEL_CAP)) {
        return -1;
    }
    if (free_slot < 0) {
        return label ? -1 : 0; /* every slot is taken by other providers: nothing to set, nothing to clear */
    }
    if (!label) {
        cred_overrides[free_slot].provider[0] = cred_overrides[free_slot].label[0] = '\0';
    } else {
        (void)snprintf(cred_overrides[free_slot].provider, sizeof cred_overrides[free_slot].provider, "%s", provider);
        (void)snprintf(cred_overrides[free_slot].label, sizeof cred_overrides[free_slot].label, "%s", label);
    }
    return 0;
}

/* ---- rules ---------------------------------------------------------------- */

static char cred_model[PIC_CRED_RULE_CAP];

void pic_cred_model(const char *model) { (void)snprintf(cred_model, sizeof cred_model, "%s", model ? model : ""); }

/* Whether TEXT matches PATTERN, '*' any run of characters. */
static int rule_match(const char *pattern, const char *text) {
    if (!*pattern) {
        return !*text;
    }
    if (*pattern == '*') {
        for (;; text++) {
            if (rule_match(pattern + 1, text)) {
                return 1;
            }
            if (!*text) {
                return 0;
            }
        }
    }
    return *text && *pattern == *text && rule_match(pattern + 1, text + 1);
}

/* Whether some text could match both A and B ('*' in either). */
static int rule_overlap(const char *a, const char *b) {
    if (!*a && !*b) {
        return 1;
    }
    if (*a == '*') {
        return rule_overlap(a + 1, b) || (*b && rule_overlap(a, b + 1));
    }
    if (*b == '*') {
        return rule_overlap(a, b + 1) || (*a && rule_overlap(a + 1, b));
    }
    return *a && *b && *a == *b && rule_overlap(a + 1, b + 1);
}

typedef struct {
    pic_cred_rule *r;
    int n, cap;
} rule_list;

static int rule_collect(void *ctx, const char *key, const char *value) {
    rule_list *l = ctx;
    if (strncmp(key, "keyFor:", 7) != 0 || !value || !*value) {
        return 0;
    }
    if (l->n == l->cap) {
        int cap = l->cap ? 2 * l->cap : 8;
        pic_cred_rule *r = realloc(l->r, (size_t)cap * sizeof *r);
        if (!r) {
            return 1;
        }
        l->r = r;
        l->cap = cap;
    }
    (void)snprintf(l->r[l->n].pattern, sizeof l->r[l->n].pattern, "%s", key + 7);
    (void)snprintf(l->r[l->n].label, sizeof l->r[l->n].label, "%s", value);
    l->n++;
    return 0;
}

int pic_cred_rules(pic_cred_rule **out) {
    rule_list l = {NULL, 0, 0};
    if (pic_settings_each(rule_collect, &l) != 0) {
        free(l.r);
        *out = NULL;
        return -1;
    }
    *out = l.r;
    return l.n;
}

const pic_cred_rule *pic_cred_rule_for(const pic_cred_rule *rules, int n, const char *model) {
    const pic_cred_rule *best = NULL;
    for (int i = 0; model && i < n; i++) {
        if (strcmp(rules[i].pattern, model) == 0) {
            return &rules[i];
        }
        if (rule_match(rules[i].pattern, model) && (!best || strlen(rules[i].pattern) > strlen(best->pattern))) {
            best = &rules[i];
        }
    }
    return best;
}

int pic_cred_rule_set(const char *provider, const char *pattern, const char *label, const char *env, const char *literal,
                      char *err, size_t errcap) {
    char key[PIC_CRED_RULE_CAP + 16], *was;
    pic_cred_rule *rules = NULL;
    size_t pn = provider ? strlen(provider) : 0;
    int n, changed;
    if (!provider || !*provider || !pattern || strncmp(pattern, provider, pn) != 0 || pattern[pn] != '/' || !pattern[pn + 1] ||
        strlen(pattern) >= PIC_CRED_RULE_CAP) {
        (void)snprintf(err, errcap, "a rule's pattern is %.64s/ and a model id, '*' for any part (%.64s/name-*)",
                       provider ? provider : "PROVIDER", provider ? provider : "PROVIDER");
        return -1;
    }
    if (label && !pic_cred_has(provider, label, env, literal)) {
        (void)snprintf(err, errcap, "%s has no key named \"%.40s\": pic auth status lists its keys", provider, label);
        return -1;
    }
    if (label && (n = pic_cred_rules(&rules)) > 0) {
        for (int i = 0; i < n; i++) {
            if (strcmp(rules[i].pattern, pattern) != 0 && strlen(rules[i].pattern) == strlen(pattern) &&
                rule_overlap(rules[i].pattern, pattern)) {
                (void)snprintf(err, errcap, "the rule %.150s already decides models this one would: remove it first, or make one longer",
                               rules[i].pattern);
                free(rules);
                return -1;
            }
        }
    }
    free(rules);
    (void)snprintf(key, sizeof key, "keyFor:%s", pattern);
    was = pic_setting(key);
    changed = label ? !was || strcmp(was, label) != 0 : was != NULL;
    free(was);
    if (changed && pic_setting_set(key, label) != 0) {
        (void)snprintf(err, errcap, "cannot save the rule in ~/.pic/pic.sqlite");
        return -1;
    }
    return changed;
}

/* The rule's label for PROVIDER's requests: MODEL (or cred_model when NULL), when it is PROVIDER's. */
static int cred_rule_of_model(const char *model, const char *provider, char *label, size_t lcap, char *pattern,
                              size_t pcap) {
    const char *m = model && *model ? model : cred_model;
    size_t pn = strlen(provider);
    pic_cred_rule *rules = NULL;
    const pic_cred_rule *r;
    int n, found = 0;
    if (!m[0] || strncmp(m, provider, pn) != 0 || m[pn] != '/' || (n = pic_cred_rules(&rules)) <= 0) {
        free(rules);
        return 0;
    }
    if ((r = pic_cred_rule_for(rules, n, m)) != NULL) {
        (void)snprintf(label, lcap, "%s", r->label);
        (void)snprintf(pattern, pcap, "%s", r->pattern);
        found = 1;
    }
    free(rules);
    return found;
}

/* PROVIDER's label for this process, or NULL. */
static const char *cred_override_of(const char *provider) {
    for (int i = 0; i < CRED_OVERRIDES; i++) {
        if (cred_overrides[i].provider[0] && strcmp(cred_overrides[i].provider, provider) == 0) {
            return cred_overrides[i].label;
        }
    }
    return NULL;
}

int pic_cred_label_check(const char *label, char *err, size_t errcap) {
    size_t n = label ? strlen(label) : 0;
    int ok = n >= 1 && n <= 32 && strcmp(label, "env") != 0 && strcmp(label, "file") != 0;
    for (size_t i = 0; ok && i < n; i++) {
        char c = label[i];
        ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
    }
    if (!ok) {
        (void)snprintf(err, errcap, "a key's label is 1-32 of a-z, 0-9, - and _, and not env or file (got \"%.40s\")",
                       label ? label : "");
        return -1;
    }
    return 0;
}

/* The row of PROVIDER's key LABEL: PROVIDER itself for "default". */
static int cred_row_name(const char *provider, const char *label, char *out, size_t cap) {
    int n = !label || !*label || strcmp(label, "default") == 0 ? snprintf(out, cap, "%s", provider)
                                                              : snprintf(out, cap, "%s:%s", provider, label);
    if (n < 0 || (size_t)n >= cap) { /* never a truncated name: it would be another row */
        out[0] = '\0';
        return -1;
    }
    return 0;
}

int pic_cred_same(const char *provider, const char *label, const char *pasted, char *err, size_t errcap) {
    char name[PIC_CRED_NAME_CAP], *plain = NULL, key[PIC_CRED_KEY_CAP + 64];
    const char *kind;
    size_t n = 0, klen;
    if (strlen(pasted) >= sizeof key) {
        return 0;
    }
    klen = pic_cred_trim(pasted, key, sizeof key); /* as the login stores it */
    unsigned char diff;
    int rc;
    if (cred_row_name(provider, label, name, sizeof name) != 0) {
        return 0;
    }
    if ((rc = open_row(name, &kind, &plain, &n, err, errcap)) != 0) {
        return rc == 1 ? 0 : -1;
    }
    diff = (unsigned char)(strcmp(kind, "api_key") != 0 || n != klen);
    for (size_t i = 0; i < n && i < klen; i++) { /* every byte, whatever differs first */
        diff |= (unsigned char)(plain[i] ^ key[i]);
    }
    free_plain(plain, n);
    pic_cred_wipe(key, sizeof key);
    return diff == 0;
}

static int login_as_trimmed(const char *provider, const char *label, const char *key, char *err, size_t errcap) {
    char name[PIC_CRED_NAME_CAP];
    if (!provider || !*provider || strchr(provider, ':')) {
        (void)snprintf(err, errcap, "no provider named, or a provider name with a ':'");
        return -1;
    }
    if (strlen(provider) >= PIC_CRED_PROVIDER_CAP) {
        (void)snprintf(err, errcap, "the provider name is too long (at most %d bytes)", PIC_CRED_PROVIDER_CAP - 1);
        return -1;
    }
    if (label && *label && strcmp(label, "default") != 0 && pic_cred_label_check(label, err, errcap) != 0) {
        return -1;
    }
    if (pic_cred_check("the key", key, err, errcap) != 0 || unlock(1, err, errcap) != 0) {
        return -1;
    }
    if (cred_row_name(provider, label, name, sizeof name) != 0) {
        (void)snprintf(err, errcap, "the key's name is too long");
        return -1;
    }
    if (put_row(name, "api_key", key, strlen(key), 1, err, errcap) != 0) {
        return -1;
    }
    cred_meta_forget(name); /* a new value: the old one's expiry is not this one's */
    cred_health_forget(name); /* ... nor its verdict */
    return 0;
}

int pic_cred_login_as(const char *provider, const char *label, const char *pasted, char *err, size_t errcap) {
    char key[PIC_CRED_KEY_CAP + 64];
    int rc;
    /* A paste's edges are not the key; too long to trim stays too long to store. */
    if (strlen(pasted) >= sizeof key) {
        (void)snprintf(err, errcap, "the key is longer than %d bytes", PIC_CRED_KEY_CAP - 1);
        return -1;
    }
    (void)pic_cred_trim(pasted, key, sizeof key);
    rc = login_as_trimmed(provider, label, key, err, errcap);
    pic_cred_wipe(key, sizeof key);
    return rc;
}

int pic_cred_verdict(const char *provider, const char *label, char *words, size_t cap) {
    char name[PIC_CRED_NAME_CAP];
    pic_key_health h;
    long long now = (long long)(pic_platform_get()->wall_ns() / 1000000);
    int def = !label || !*label || strcmp(label, "default") == 0;
    (void)snprintf(name, sizeof name, "%s%s%s", provider, def ? "" : ":", def ? "" : label);
    words[0] = '\0';
    (void)pic_cred_health_of(name, &h);
    if (h.state == PIC_KEY_INVALID) {
        pic_cred_failure_message(provider, def ? "default" : label, &h, now, words, cap);
        return 1;
    }
    if (pic_cred_key_bad(&h, now)) {
        pic_cred_failure_message(provider, def ? "default" : label, &h, now, words, cap);
        return 2;
    }
    return 0;
}

int pic_cred_login_exact(const char *provider, const char *key, char *err, size_t errcap) {
    return login_as_trimmed(provider, NULL, key, err, errcap);
}

int pic_cred_login_command(const char *provider, const char *label, const char *command, char *err, size_t errcap) {
    char name[PIC_CRED_NAME_CAP];
    if (!provider || !*provider || strchr(provider, ':') || strlen(provider) >= PIC_CRED_PROVIDER_CAP) {
        (void)snprintf(err, errcap, "no provider named, or a provider name with a ':'");
        return -1;
    }
    if (label && *label && strcmp(label, "default") != 0 && pic_cred_label_check(label, err, errcap) != 0) {
        return -1;
    }
    if (!command || !*command || strlen(command) >= 1024 || strchr(command, '\n')) {
        (void)snprintf(err, errcap, "the key command is one line, at most 1023 bytes");
        return -1;
    }
    if (!pic_platform_get()->key_command) {
        (void)snprintf(err, errcap, "this build starts no processes, so a key cannot come from a command");
        return -1;
    }
    if (unlock(1, err, errcap) != 0) {
        return -1;
    }
    if (cred_row_name(provider, label, name, sizeof name) != 0) {
        (void)snprintf(err, errcap, "the key's name is too long");
        return -1;
    }
    if (put_row(name, "command", command, strlen(command), 1, err, errcap) != 0) {
        return -1;
    }
    cred_health_forget(name);
    cred_meta_forget(name);
    return 0;
}

/* This installation's salt for hashing a variable's value (picu_meta), made
 * on first use: 0 with 16 bytes in salt, or -1. */
static unsigned char cred_salt_bytes[16];
static int cred_salt_known;

/* The salt's hex in picu_meta into salt: 0, or -1 when it is missing or damaged. */
static int cred_salt_read(sqlite3 *db, unsigned char salt[16]) {
    sqlite3_stmt *q = NULL;
    int rc = -1;
    if (sqlite3_prepare_v2(db, "SELECT value FROM picu_meta WHERE key = 'credential_salt'", -1, &q, NULL) == SQLITE_OK &&
        sqlite3_step(q) == SQLITE_ROW && sqlite3_column_bytes(q, 0) == 32) {
        const char *v = (const char *)sqlite3_column_text(q, 0);
        rc = 0;
        for (int i = 0; i < 16; i++) {
            unsigned int b;
            if (sscanf(v + 2 * i, "%2x", &b) != 1) {
                rc = -1;
                break;
            }
            salt[i] = (unsigned char)b;
        }
    }
    sqlite3_finalize(q);
    return rc;
}

static int cred_salt(unsigned char salt[16]) {
    sqlite3 *db = pic_userdb(NULL, 0);
    sqlite3_stmt *q = NULL;
    unsigned char fresh[16];
    char hex[33];
    if (cred_salt_known) {
        memcpy(salt, cred_salt_bytes, 16);
        return 0;
    }
    if (!db) {
        return -1;
    }
    if (cred_salt_read(db, salt) != 0) { /* the first time: made, unless another process just did */
        if (random_bytes(fresh, sizeof fresh) != 0) {
            return -1;
        }
        for (int i = 0; i < 16; i++) {
            (void)snprintf(hex + 2 * i, 3, "%02x", fresh[i]);
        }
        if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO picu_meta(key, value) VALUES('credential_salt', ?1)", -1, &q,
                               NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, hex, -1, SQLITE_STATIC);
            (void)sqlite3_step(q);
        }
        sqlite3_finalize(q);
        if (cred_salt_read(db, salt) != 0) {
            return -1;
        }
    }
    memcpy(cred_salt_bytes, salt, 16);
    cred_salt_known = 1;
    return 0;
}

/* The name a value from outside the store is kept under: PREFIX:WHAT: and
 * twelve hex digits of HMAC-SHA256 over it under the install's salt, so a
 * changed value is a new name and the name says nothing of the value. */
static void cred_outside_name(const char *prefix, const char *what, const char *value, char *out, size_t cap) {
    unsigned char salt[16], mac[32];
    br_hmac_key_context kc;
    br_hmac_context hc;
    char hex[13];
    int n;
    out[0] = '\0';
    if (cred_salt(salt) != 0) { /* no salt, no name: no health is kept for it */
        return;
    }
    br_hmac_key_init(&kc, &br_sha256_vtable, salt, sizeof salt);
    br_hmac_init(&hc, &kc, 0);
    br_hmac_update(&hc, value, strlen(value));
    br_hmac_out(&hc, mac);
    for (int i = 0; i < 6; i++) {
        (void)snprintf(hex + 2 * i, 3, "%02x", mac[i]);
    }
    n = snprintf(out, cap, "%s:%s:%s", prefix, what, hex);
    if (n < 0 || (size_t)n >= cap) {
        out[0] = '\0';
    }
    pic_cred_wipe(&kc, sizeof kc);
    pic_cred_wipe(&hc, sizeof hc);
    pic_cred_wipe(mac, sizeof mac);
}

/* The oldest named row of PROVIDER, into name: 1, or 0 when it has none. */
static int cred_oldest_named(const char *provider, char *name, size_t cap) {
    sqlite3 *db = pic_userdb(NULL, 0);
    sqlite3_stmt *q = NULL;
    int found = 0;
    if (db && sqlite3_prepare_v2(db, "SELECT name FROM picu_credential WHERE substr(name, 1, length(?1) + 1) = ?1 || ':'"
                                     " ORDER BY created_ms, name LIMIT 1",
                                 -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, provider, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            (void)snprintf(name, cap, "%s", (const char *)sqlite3_column_text(q, 0));
            found = 1;
        }
    }
    sqlite3_finalize(q);
    return found;
}

/* Which credential a request for PROVIDER uses, opening nothing. */
typedef struct {
    pic_cred_source source;
    char row[PIC_CRED_NAME_CAP];   /* a stored one's row */
    char label[PIC_CRED_LABEL_CAP];
    const char *value;             /* the literal's or the variable's value */
    char missing[200];             /* a chosen label PROVIDER does not have: why */
    char rule[PIC_CRED_RULE_CAP];  /* the rule that chose label, or "" */
} cred_choice;

static void cred_choose_for(const char *provider, const char *env, const char *literal, const char *model,
                            const char *label_override, cred_choice *c) {
    const char *v = env && *env ? getenv(env) : NULL, *kind;
    char setting[160], *chosen = NULL, ruled[PIC_CRED_LABEL_CAP];
    const char *label = NULL;
    memset(c, 0, sizeof *c);
    v = v && *v ? v : NULL;
    if (!provider || !*provider) {
        provider = "";
    } else if (label_override && *label_override) {
        label = label_override;
    } else if (!label_override && cred_override_of(provider)) {
        label = cred_override_of(provider);
    } else if (cred_rule_of_model(model, provider, ruled, sizeof ruled, c->rule, sizeof c->rule)) {
        label = ruled;
    } else {
        (void)snprintf(setting, sizeof setting, "activeKey:%s", provider);
        label = chosen = pic_setting(setting);
    }
    if (label && *label) {
        (void)snprintf(c->label, sizeof c->label, "%s", label);
        if (strcmp(label, "env") == 0) {
            if (v) {
                c->source = PIC_CRED_ENV;
                c->value = v;
            } else {
                (void)snprintf(c->missing, sizeof c->missing, "the key \"env\" is chosen for %s but %s is not set", provider,
                               env && *env ? env : "its variable");
            }
        } else if (strcmp(label, "file") == 0) {
            if (literal && *literal) {
                c->source = PIC_CRED_LITERAL;
                c->value = literal;
            } else {
                (void)snprintf(c->missing, sizeof c->missing, "the key \"file\" is chosen for %s but the models file gives none",
                               provider);
            }
        } else {
            if (cred_row_name(provider, label, c->row, sizeof c->row) == 0 && (kind = stored_kind(c->row))) {
                c->source = strcmp(kind, "oauth") == 0 ? PIC_CRED_STORED_OAUTH : PIC_CRED_STORED_KEY;
            } else {
                (void)snprintf(c->missing, sizeof c->missing,
                               "%s has no key named \"%.40s\": pic auth status lists its keys", provider, label);
                c->row[0] = '\0';
            }
        }
        free(chosen);
        return;
    }
    free(chosen);
    if (*provider && (kind = stored_kind(provider))) {
        (void)snprintf(c->row, sizeof c->row, "%s", provider);
        (void)snprintf(c->label, sizeof c->label, "default");
        c->source = strcmp(kind, "oauth") == 0 ? PIC_CRED_STORED_OAUTH : PIC_CRED_STORED_KEY;
    } else if (*provider && cred_oldest_named(provider, c->row, sizeof c->row)) {
        (void)snprintf(c->label, sizeof c->label, "%s", strchr(c->row, ':') + 1);
        c->source = strcmp(stored_kind(c->row), "oauth") == 0 ? PIC_CRED_STORED_OAUTH : PIC_CRED_STORED_KEY;
    } else if (literal && *literal) {
        (void)snprintf(c->label, sizeof c->label, "file");
        c->source = PIC_CRED_LITERAL;
        c->value = literal;
    } else if (v) {
        (void)snprintf(c->label, sizeof c->label, "env");
        c->source = PIC_CRED_ENV;
        c->value = v;
    }
}

static void cred_choose(const char *provider, const char *env, const char *literal, cred_choice *c) {
    cred_choose_for(provider, env, literal, NULL, NULL, c);
}

/* The health name of choice C. */
static void cred_choice_name(const cred_choice *c, const char *provider, const char *env, char *out, size_t cap) {
    if (c->source == PIC_CRED_ENV) {
        cred_outside_name("env", env, c->value, out, cap);
    } else if (c->source == PIC_CRED_LITERAL) {
        cred_outside_name("file", provider, c->value, out, cap);
    } else {
        (void)snprintf(out, cap, "%s", c->row);
    }
}

int pic_cred_rerun(const char *provider, const char *env, const char *literal, char *buf, size_t cap, char *err,
                   size_t errcap) {
    cred_choice c;
    const char *kind;
    char *plain = NULL, was[PIC_CRED_KEY_CAP] = "";
    size_t n = 0;
    int rc, i;
    cred_choose(provider, env, literal, &c);
    if (c.source != PIC_CRED_STORED_KEY || !c.row[0] || !(kind = stored_kind(c.row)) || strcmp(kind, "command") != 0) {
        return 0;
    }
    if ((i = cmd_slot(c.row, 0)) >= 0) {
        (void)snprintf(was, sizeof was, "%s", cmd_cache[i].value);
    }
    if ((rc = open_row(c.row, &kind, &plain, &n, err, errcap)) != 0) {
        pic_cred_wipe(was, sizeof was);
        return rc == 1 ? 0 : -1;
    }
    rc = cmd_key(c.row, plain, 1, buf, cap, err, errcap);
    free_plain(plain, n);
    if (rc == 0) {
        rc = strcmp(was, buf) != 0; /* a new value: the key was rotated, so the request goes once more */
        if (!rc) {
            pic_cred_wipe(buf, cap);
        }
    }
    pic_cred_wipe(was, sizeof was);
    return rc;
}

int pic_cred_active(const char *provider, const char *env, const char *literal, pic_cred_used *out) {
    cred_choice c;
    cred_choose(provider, env, literal, &c);
    memset(out, 0, sizeof *out);
    if (c.source == PIC_CRED_NONE) {
        return -1;
    }
    cred_choice_name(&c, provider, env, out->name, sizeof out->name);
    (void)snprintf(out->label, sizeof out->label, "%s", c.label);
    (void)snprintf(out->rule, sizeof out->rule, "%s", c.rule);
    return 0;
}

pic_cred_source pic_cred_source_of(const char *provider, const char *env, const char *literal) {
    cred_choice c;
    cred_choose(provider, env, literal, &c);
    return c.source;
}

void pic_cred_describe(const char *provider, const char *env, const char *literal, char *out, size_t cap) {
    const char *v = env && *env ? getenv(env) : NULL;
    int env_set = v && *v, lit = literal && *literal;
    char also[160] = "";
    cred_choice c;
    cred_choose(provider, env, literal, &c);
    switch (c.source) {
    case PIC_CRED_STORED_OAUTH:
    case PIC_CRED_STORED_KEY:
        if (lit || env_set) {
            (void)snprintf(also, sizeof also, "; %s also set", env_set ? env : "the models file's apiKey");
        }
        (void)snprintf(out, cap, "%s%s%s (in use%s)", c.source == PIC_CRED_STORED_OAUTH ? "stored sign-in" : "stored key",
                       strcmp(c.label, "default") != 0 ? " " : "", strcmp(c.label, "default") != 0 ? c.label : "", also);
        break;
    case PIC_CRED_LITERAL:
        (void)snprintf(out, cap, "models.json apiKey (in use%s%s%s)", env_set ? "; " : "", env_set ? env : "",
                       env_set ? " also set" : "");
        break;
    case PIC_CRED_ENV:
        (void)snprintf(out, cap, "%s (in use)", env);
        break;
    default:
        (void)snprintf(out, cap, "%s", c.missing[0] ? c.missing : "none");
    }
}

int pic_cred_has(const char *provider, const char *label, const char *env, const char *literal) {
    char row[PIC_CRED_NAME_CAP];
    const char *v = env && *env ? getenv(env) : NULL;
    if (!provider || !*provider || !label || !*label) {
        return 0;
    }
    if (strcmp(label, "env") == 0) {
        return v && *v;
    }
    if (strcmp(label, "file") == 0) {
        return literal && *literal;
    }
    return cred_row_name(provider, label, row, sizeof row) == 0 && stored_kind(row) != NULL;
}

/* PAT's occurrences in MSG, each with the run of key-like characters around
 * it, become [key]. */
static void cred_scrub_one(char *msg, const char *pat, size_t pn) {
    char *p = msg;
    while ((p = strstr(p, pat))) {
        char *a = p, *b = p + pn;
        while (a > msg && (isalnum((unsigned char)a[-1]) || a[-1] == '-' || a[-1] == '_' || a[-1] == '*')) {
            a--;
        }
        while (isalnum((unsigned char)*b) || *b == '-' || *b == '_' || *b == '*') {
            b++;
        }
        memmove(a + 5, b, strlen(b) + 1);
        memcpy(a, "[key]", 5);
        p = a + 5;
    }
}

void pic_cred_scrub(char *msg, const char *key) {
    char part[16];
    size_t kn = key ? strlen(key) : 0;
    if (kn < 8) {
        return;
    }
    cred_scrub_one(msg, key, kn);
    if (kn >= 12) {
        (void)snprintf(part, sizeof part, "%.8s", key);
        cred_scrub_one(msg, part, 8);
        (void)snprintf(part, sizeof part, "%s", key + kn - 4);
        cred_scrub_one(msg, part, 4);
    }
}

int pic_cred_use(const char *provider, const char *label, const char *env, const char *literal, char *err, size_t errcap) {
    char setting[160], row[PIC_CRED_NAME_CAP];
    const char *v = env && *env ? getenv(env) : NULL;
    int has;
    if (!provider || !*provider || !label || !*label) {
        (void)snprintf(err, errcap, "name a provider and one of its keys");
        return -1;
    }
    if (strcmp(label, "env") == 0) {
        has = v && *v;
    } else if (strcmp(label, "file") == 0) {
        has = literal && *literal;
    } else {
        has = cred_row_name(provider, label, row, sizeof row) == 0 && stored_kind(row) != NULL;
    }
    if (!has) {
        if (strcmp(label, "env") == 0 && env && *env) {
            (void)snprintf(err, errcap, "%s has no key named \"env\": %s is not set", provider, env);
        } else {
            (void)snprintf(err, errcap, "%s has no key named \"%.40s\": pic auth status lists its keys", provider, label);
        }
        return -1;
    }
    (void)snprintf(setting, sizeof setting, "activeKey:%s", provider);
    if (pic_setting_set(setting, label) != 0) {
        (void)snprintf(err, errcap, "cannot write ~/.pic/pic.sqlite");
        return -1;
    }
    return 0;
}

int pic_cred_entries(const char *provider, const char *env, const char *literal,
                     int (*fn)(void *ctx, const pic_cred_entry *e), void *ctx) {
    sqlite3 *db = pic_userdb(NULL, 0);
    sqlite3_stmt *q = NULL;
    const char *v = env && *env ? getenv(env) : NULL;
    cred_choice c;
    char name[PIC_CRED_NAME_CAP];
    int stop = 0;
    pic_cred_entry e;
    if (!db || !provider || sqlite3_prepare_v2(db, "SELECT name, kind, created_ms, coalesce(used_ms, 0) FROM picu_credential"
                                                   " WHERE name = ?1 OR substr(name, 1, length(?1) + 1) = ?1 || ':'"
                                                   " ORDER BY name != ?1, created_ms, name",
                                               -1, &q, NULL) != SQLITE_OK) {
        return -1;
    }
    cred_choose(provider, env, literal, &c);
    sqlite3_bind_text(q, 1, provider, -1, SQLITE_STATIC);
    while (!stop && sqlite3_step(q) == SQLITE_ROW) {
        const char *row = (const char *)sqlite3_column_text(q, 0), *colon = strchr(row, ':');
        memset(&e, 0, sizeof e);
        e.provider = provider;
        e.name = row;
        e.label = colon ? colon + 1 : "default";
        e.kind = cred_kind_of((const char *)sqlite3_column_text(q, 1));
        e.active = (c.source == PIC_CRED_STORED_KEY || c.source == PIC_CRED_STORED_OAUTH) && strcmp(c.row, row) == 0;
        e.created_ms = sqlite3_column_int64(q, 2);
        e.used_ms = sqlite3_column_int64(q, 3);
        stop = fn(ctx, &e);
    }
    sqlite3_finalize(q);
    if (!stop && v && *v) {
        cred_outside_name("env", env, v, name, sizeof name);
        memset(&e, 0, sizeof e);
        e.provider = provider;
        e.name = name;
        e.label = "env";
        e.kind = "env";
        e.env = env;
        e.active = c.source == PIC_CRED_ENV;
        stop = fn(ctx, &e);
    }
    if (!stop && literal && *literal) {
        cred_outside_name("file", provider, literal, name, sizeof name);
        memset(&e, 0, sizeof e);
        e.provider = provider;
        e.name = name;
        e.label = "file";
        e.kind = "file";
        e.active = c.source == PIC_CRED_LITERAL;
        (void)fn(ctx, &e);
    }
    return 0;
}

/* ---- what pic remembers of a key ------------------------------------------ */

static const char *const cred_key_states[] = {"unknown", "ok", "invalid", "credit", "limited", "transient", "other"};

const char *pic_key_state_name(pic_key_state s) {
    return (unsigned)s < sizeof cred_key_states / sizeof cred_key_states[0] ? cred_key_states[s] : "unknown";
}

int pic_cred_health_note(const char *name, const pic_key_health *h) {
    sqlite3 *db = pic_userdb(NULL, 0);
    sqlite3_stmt *q = NULL;
    int rc = -1;
    if (h->state != PIC_KEY_OK && h->state != PIC_KEY_INVALID && h->state != PIC_KEY_CREDIT && h->state != PIC_KEY_LIMITED) {
        return 0; /* says nothing about the key */
    }
    if (!db || !name || !*name) {
        return -1;
    }
    /* A failure seen again keeps the time it was first seen ("out of credit since"). */
    if (sqlite3_prepare_v2(db,
                           "INSERT INTO picu_credential_health(name, state, reason, status, until_ms, checked_ms, remaining, unit, probed_ms,"
                           " answered_ms, valid_ms, windows_json)"
                           " VALUES(?1, ?2, nullif(?3, ''), nullif(?4, 0), nullif(?5, 0), ?6, ?7, nullif(?8, ''), nullif(?9, 0),"
                           " nullif(?10, 0), nullif(?11, 0), CASE WHEN ?12 THEN nullif(?13, '') ELSE NULL END)"
                           " ON CONFLICT(name) DO UPDATE SET reason = excluded.reason, status = excluded.status,"
                           " until_ms = excluded.until_ms, remaining = coalesce(excluded.remaining, remaining),"
                           " unit = CASE WHEN excluded.remaining IS NULL THEN unit ELSE excluded.unit END,"
                           " probed_ms = coalesce(excluded.probed_ms, probed_ms),"
                           " answered_ms = coalesce(excluded.answered_ms, answered_ms), valid_ms = coalesce(excluded.valid_ms, valid_ms),"
                           " windows_json = CASE WHEN ?12 THEN excluded.windows_json ELSE windows_json END,"
                           " checked_ms = CASE WHEN state = excluded.state AND state != 'ok' THEN checked_ms"
                           "   ELSE excluded.checked_ms END, state = excluded.state",
                           -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 2, pic_key_state_name(h->state), -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 3, h->reason, -1, SQLITE_STATIC);
        sqlite3_bind_int(q, 4, h->status);
        sqlite3_bind_int64(q, 5, h->until_ms);
        sqlite3_bind_int64(q, 6, h->checked_ms ? h->checked_ms : cred_now_ms());
        if (h->has_remaining) {
            sqlite3_bind_double(q, 7, h->remaining);
        }
        sqlite3_bind_text(q, 8, h->currency, -1, SQLITE_STATIC);
        sqlite3_bind_int64(q, 9, h->probed_ms);
        sqlite3_bind_int64(q, 10, h->answered_ms);
        sqlite3_bind_int64(q, 11, h->valid_ms);
        sqlite3_bind_int(q, 12, h->has_windows ? 1 : 0);
        sqlite3_bind_text(q, 13, h->has_windows ? h->windows_json : "", -1, SQLITE_STATIC);
        rc = sqlite3_step(q) == SQLITE_DONE ? 0 : -1;
    }
    sqlite3_finalize(q);
    q = NULL;
    /* An earlier value of the same variable starts nothing: its state goes. */
    if (rc == 0 && (strncmp(name, "env:", 4) == 0 || strncmp(name, "file:", 5) == 0) && strchr(strchr(name, ':') + 1, ':') &&
        sqlite3_prepare_v2(db, "DELETE FROM picu_credential_health WHERE name != ?1 AND substr(name, 1, ?2) = substr(?1, 1, ?2)",
                           -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        sqlite3_bind_int(q, 2, (int)(strrchr(name, ':') - name + 1));
        (void)sqlite3_step(q);
    }
    sqlite3_finalize(q);
    return rc;
}

int pic_cred_health_of(const char *name, pic_key_health *h) {
    sqlite3 *db = pic_userdb(NULL, 0);
    sqlite3_stmt *q = NULL;
    int found = 0;
    memset(h, 0, sizeof *h);
    if (db && name && sqlite3_prepare_v2(db, "SELECT state, coalesce(reason, ''), coalesce(status, 0), coalesce(until_ms, 0),"
                                             " checked_ms, remaining, coalesce(unit, ''), coalesce(probed_ms, 0), coalesce(answered_ms, 0),"
                                             " coalesce(valid_ms, 0), coalesce(windows_json, '') FROM picu_credential_health WHERE name = ?1",
                                         -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            const char *state = (const char *)sqlite3_column_text(q, 0);
            for (size_t i = 0; i < sizeof cred_key_states / sizeof cred_key_states[0]; i++) {
                if (strcmp(state, cred_key_states[i]) == 0) {
                    h->state = (pic_key_state)i;
                }
            }
            (void)snprintf(h->reason, sizeof h->reason, "%s", (const char *)sqlite3_column_text(q, 1));
            h->status = sqlite3_column_int(q, 2);
            h->until_ms = sqlite3_column_int64(q, 3);
            h->checked_ms = sqlite3_column_int64(q, 4);
            if (sqlite3_column_type(q, 5) != SQLITE_NULL) {
                h->remaining = sqlite3_column_double(q, 5);
                h->has_remaining = 1;
            }
            (void)snprintf(h->currency, sizeof h->currency, "%s", (const char *)sqlite3_column_text(q, 6));
            h->probed_ms = sqlite3_column_int64(q, 7);
            h->answered_ms = sqlite3_column_int64(q, 8);
            h->valid_ms = sqlite3_column_int64(q, 9);
            (void)snprintf(h->windows_json, sizeof h->windows_json, "%s", (const char *)sqlite3_column_text(q, 10));
            h->has_windows = h->windows_json[0] != '\0';
            found = 1;
        }
    }
    sqlite3_finalize(q);
    return found;
}

int pic_cred_health_probed(const char *name, long long now_ms, int status, const char *reason) {
    sqlite3 *db = pic_userdb(NULL, 0);
    sqlite3_stmt *q = NULL;
    int rc = -1;
    if (!db || !name || !*name) {
        return -1;
    }
    if (sqlite3_prepare_v2(db,
                           "INSERT INTO picu_credential_health(name, state, reason, status, checked_ms, probed_ms)"
                           " VALUES(?1, 'other', nullif(?2, ''), nullif(?3, 0), ?4, ?4)"
                           " ON CONFLICT(name) DO UPDATE SET probed_ms = excluded.probed_ms",
                           -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, name, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 2, reason ? reason : "", -1, SQLITE_STATIC);
        sqlite3_bind_int(q, 3, status);
        sqlite3_bind_int64(q, 4, now_ms);
        rc = sqlite3_step(q) == SQLITE_DONE ? 0 : -1;
    }
    sqlite3_finalize(q);
    return rc;
}

/* ---- reading a refusal ------------------------------------------------------ */

static const pic_cred_health_ops *cred_failure_ops;

void pic_cred_health_register(const pic_cred_health_ops *ops) { cred_failure_ops = ops; }

void pic_cred_classify(const char *provider, int status, const char *body, const char *message, const char *ratelimit,
                       const char *retry_after, long long now_ms, pic_key_health *h) {
    memset(h, 0, sizeof *h);
    h->status = status;
    h->checked_ms = now_ms;
    if (cred_failure_ops && cred_failure_ops->classify) {
        cred_failure_ops->classify(provider, status, body ? body : "", message ? message : "", ratelimit ? ratelimit : "",
                              retry_after ? retry_after : "", now_ms, h);
        return;
    }
    /* No component: the status alone. A 429 is a limit only when it says to wait a minute or more. */
    (void)snprintf(h->reason, sizeof h->reason, "%.199s", message ? message : "");
    if (status == 401 || status == 403) {
        h->state = PIC_KEY_INVALID;
    } else if (status == 402) {
        h->state = PIC_KEY_CREDIT;
    } else if (status == 429) {
        char *end;
        long secs = retry_after && *retry_after ? strtol(retry_after, &end, 10) : 0;
        h->state = retry_after && *retry_after && *end == '\0' && secs >= 60 ? PIC_KEY_LIMITED : PIC_KEY_TRANSIENT;
        h->until_ms = h->state == PIC_KEY_LIMITED ? now_ms + secs * 1000LL : 0;
    } else if (status == 529 || status >= 500) {
        h->state = PIC_KEY_TRANSIENT;
    } else {
        h->state = PIC_KEY_OTHER;
    }
}

void pic_cred_failure_message(const char *provider, const char *label, const pic_key_health *h, long long now_ms,
                              char *out, size_t cap) {
    if (cred_failure_ops && cred_failure_ops->message) {
        cred_failure_ops->message(provider, label, h, now_ms, out, cap);
        return;
    }
    (void)snprintf(out, cap, "HTTP %d%s%s", h->status, h->reason[0] ? ": " : "", h->reason);
}

/* With nothing registered: plain words, the status, and no choice but to stop or change model. */
void pic_cred_key_headline(const char *provider, const char *label, const pic_key_health *h, long long now_ms, char *out,
                           size_t cap) {
    if (cred_failure_ops && cred_failure_ops->headline) {
        cred_failure_ops->headline(provider, label, h, now_ms, out, cap);
        return;
    }
    (void)snprintf(out, cap, "%s refused the key \"%s\" (%s, HTTP %d).", provider, label, pic_key_state_name(h->state),
                   h->status);
}

const char *pic_cred_key_offers(pic_key_state state, int have_other) {
    return cred_failure_ops && cred_failure_ops->offers ? cred_failure_ops->offers(state, have_other) : "m";
}

void pic_cred_key_phrase(const pic_key_health *h, long long now_ms, char *out, size_t cap) {
    if (cred_failure_ops && cred_failure_ops->phrase) {
        cred_failure_ops->phrase(h, now_ms, out, cap);
        return;
    }
    if (h->status) {
        (void)snprintf(out, cap, "%s (HTTP %d)", pic_key_state_name(h->state), h->status);
    } else {
        (void)snprintf(out, cap, "%s", pic_key_state_name(h->state));
    }
}

void pic_cred_key_alert(const pic_key_health *h, long long now_ms, char *out, size_t cap) {
    if (cred_failure_ops && cred_failure_ops->alert) {
        cred_failure_ops->alert(h, now_ms, out, cap);
        return;
    }
    (void)snprintf(out, cap, "%s", pic_cred_key_bad(h, now_ms) ? "! key" : "");
}

int pic_cred_key_bad(const pic_key_health *h, long long now_ms) {
    if (cred_failure_ops && cred_failure_ops->bad) {
        return cred_failure_ops->bad(h, now_ms);
    }
    return h->state == PIC_KEY_INVALID || h->state == PIC_KEY_CREDIT || (h->state == PIC_KEY_LIMITED && h->until_ms > now_ms);
}

void pic_cred_key_until(long long until_ms, long long now_ms, char *out, size_t cap) {
    if (cred_failure_ops && cred_failure_ops->until) {
        cred_failure_ops->until(until_ms, now_ms, out, cap);
        return;
    }
    (void)snprintf(out, cap, "in %lld min", (until_ms - now_ms + 59999) / 60000);
}

int pic_cred_parse_windows(const char *provider, const char *ratelimit, const char *source, long long now_ms,
                           char *out_json, size_t cap) {
    if (out_json && cap) {
        out_json[0] = '\0';
    }
    if (cred_failure_ops && cred_failure_ops->parse_windows && ratelimit && *ratelimit) {
        return cred_failure_ops->parse_windows(provider ? provider : "", ratelimit, source ? source : "header", now_ms,
                                               out_json, cap);
    }
    return 0;
}

int pic_cred_windows_decode(const char *json, pic_quota_window *out, int max) {
    sqlite3 *db = NULL, *own = NULL;
    sqlite3_stmt *q = NULL;
    int n = 0;
    if (!json || !*json || !out || max <= 0) {
        return 0;
    }
    db = pic_userdb(NULL, 0);
    if (!db && sqlite3_open_v2(":memory:", &own, SQLITE_OPEN_READWRITE | SQLITE_OPEN_MEMORY, NULL) == SQLITE_OK) {
        db = own;
    }
    if (db && sqlite3_prepare_v2(
                  db,
                  "SELECT coalesce(json_extract(value, '$.label'), json_extract(value, '$.name'), ''),"
                  " coalesce(json_extract(value, '$.used_pct'), -1.0),"
                  " coalesce(json_extract(value, '$.remaining'), -1),"
                  " coalesce(json_extract(value, '$.limit'), -1),"
                  " coalesce(json_extract(value, '$.unit'), ''),"
                  " coalesce(json_extract(value, '$.reset_ms'), 0),"
                  " coalesce(json_extract(value, '$.observed_ms'), 0),"
                  " coalesce(json_extract(value, '$.source'), '')"
                  " FROM json_each(?1) WHERE json_valid(?1) AND json_type(?1) = 'array' AND type = 'object'",
                  -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, json, -1, SQLITE_STATIC);
        while (n < max && sqlite3_step(q) == SQLITE_ROW) {
            const char *lab = (const char *)sqlite3_column_text(q, 0);
            if (!lab || !*lab) {
                continue;
            }
            memset(&out[n], 0, sizeof out[n]);
            (void)snprintf(out[n].label, sizeof out[n].label, "%s", lab);
            out[n].used_pct = sqlite3_column_double(q, 1);
            out[n].remaining = sqlite3_column_int64(q, 2);
            out[n].limit = sqlite3_column_int64(q, 3);
            (void)snprintf(out[n].unit, sizeof out[n].unit, "%s", (const char *)sqlite3_column_text(q, 4));
            if (!out[n].unit[0] && out[n].used_pct >= 0.0) {
                (void)snprintf(out[n].unit, sizeof out[n].unit, "pct");
            }
            out[n].reset_ms = sqlite3_column_int64(q, 5);
            out[n].observed_ms = sqlite3_column_int64(q, 6);
            (void)snprintf(out[n].source, sizeof out[n].source, "%s", (const char *)sqlite3_column_text(q, 7));
            n++;
        }
    }
    sqlite3_finalize(q);
    sqlite3_close(own);
    return n;
}

void pic_cred_windows_inline(const pic_quota_window *w, int n, long long now_ms, int *exhausted, char *out, size_t cap) {
    if (exhausted) {
        *exhausted = 0;
    }
    if (out && cap) {
        out[0] = '\0';
    }
    if (cred_failure_ops && cred_failure_ops->windows_inline) {
        cred_failure_ops->windows_inline(w, n, now_ms, exhausted, out, cap);
    }
}

void pic_cred_windows_cli(const pic_quota_window *w, int n, long long now_ms, char *out, size_t cap) {
    if (out && cap) {
        out[0] = '\0';
    }
    if (cred_failure_ops && cred_failure_ops->windows_cli) {
        cred_failure_ops->windows_cli(w, n, now_ms, out, cap);
    }
}

void pic_cred_windows_detail(const pic_quota_window *w, int n, long long now_ms, char *out, size_t cap) {
    if (out && cap) {
        out[0] = '\0';
    }
    if (cred_failure_ops && cred_failure_ops->windows_detail) {
        cred_failure_ops->windows_detail(w, n, now_ms, out, cap);
    }
}

void pic_cred_meter(double rem_pct, int width, char *out, size_t cap) {
    if (out && cap) {
        out[0] = '\0';
    }
    if (cred_failure_ops && cred_failure_ops->meter) {
        cred_failure_ops->meter(rem_pct, width, out, cap);
    }
}

void pic_cred_age_str(long long at_ms, long long now_ms, char *out, size_t cap) {
    if (out && cap) {
        out[0] = '\0';
    }
    if (cred_failure_ops && cred_failure_ops->age_str) {
        cred_failure_ops->age_str(at_ms, now_ms, out, cap);
    }
}

/* What a request whose credential is sealed is told when there is no terminal to ask for the
 * passphrase on: the ways out, in one sentence. */
static void locked_sentence(const char *provider, const char *env, int oauth, char *err, size_t errcap) {
    if (env && *env) {
        (void)snprintf(err, errcap,
                       "the %s for %s is sealed in the credential store and there is no terminal to ask for its"
                       " passphrase: export %s and run `pic auth use %s env`, or see `pic help credentials`",
                       oauth ? "sign-in" : "key", provider, env, provider);
    } else {
        (void)snprintf(err, errcap,
                       "the %s for %s is sealed in the credential store and there is no terminal to ask for its"
                       " passphrase: see `pic help credentials`",
                       oauth ? "sign-in" : "key", provider);
    }
}

/* Error message when no credential is stored or set for PROVIDER (which expects ENV). */
static void cred_missing_none(const char *provider, const char *env, char *err, size_t errcap) {
    if (pic_cred_oauth_label(provider)) {
        (void)snprintf(err, errcap,
                       "%s is not set and nothing is stored for %s: run `pic auth login %s` (%s), or `pic login %s`"
                       " for an API key",
                       env, provider, provider, pic_cred_oauth_label(provider), provider);
        return;
    }
    (void)snprintf(err, errcap, "%s is not set and no key is stored for %s: run `pic login %s`", env,
                   provider && *provider ? provider : "this provider", provider && *provider ? provider : "PROVIDER");
}

/* Preflight check for an already-chosen credential C without unlocking the store: 0 when a key
 * is available (or none is needed), -1 with err naming the missing variable or label. */
static int cred_preflight_choice(const cred_choice *c, const char *provider, const char *env, char *err,
                                 size_t errcap) {
    if (c->missing[0]) {
        (void)snprintf(err, errcap, "%s", c->missing);
        return -1;
    }
    if (c->source == PIC_CRED_NONE) {
        if (!env || !*env) {
            return 0; /* a server that needs no key */
        }
        cred_missing_none(provider, env, err, errcap);
        return -1;
    }
    if (c->source == PIC_CRED_ENV || c->source == PIC_CRED_LITERAL) {
        const char *what = c->source == PIC_CRED_LITERAL ? "the models file's apiKey" : env;
        if (pic_cred_check(what, c->value, err, errcap) != 0) {
            return -1;
        }
    }
    return 0;
}

int pic_cred_get_as(const char *provider, const char *env, const char *literal, char *buf, size_t cap, pic_cred_used *used,
                    char *err, size_t errcap) {
    cred_choice c;
    const char *what;
    size_t n;
    cred_choose(provider, env, literal, &c);
    if (used) {
        memset(used, 0, sizeof *used);
    }
    if (c.missing[0]) {
        (void)snprintf(err, errcap, "%s", c.missing);
        return -1;
    }
    if (c.source == PIC_CRED_STORED_KEY || c.source == PIC_CRED_STORED_OAUTH) {
        char why[256] = "";
        int got = stored_key(c.row, buf, cap, why, sizeof why);
        if (got < 0 && no_terminal && !unlocked) {
            locked_sentence(provider, env, c.source == PIC_CRED_STORED_OAUTH, err, errcap);
            return -1;
        }
        if (got != 0) {
            /* a stored credential owns the provider: no fall back to the variable */
            (void)snprintf(err, errcap, "%s", got < 0 ? why : "the stored key went away while it was read");
            return -1;
        }
    } else if (c.source == PIC_CRED_NONE) {
        if (!env || !*env) {
            return 1; /* nothing configured and nothing stored: a server that needs no key */
        }
        cred_missing_none(provider, env, err, errcap);
        return -1;
    } else {
        what = c.source == PIC_CRED_LITERAL ? "the models file's apiKey" : env;
        n = strlen(c.value);
        if (n >= cap) {
            (void)snprintf(err, errcap, "%s is longer than %zu bytes", what, cap - 1);
            return -1;
        }
        if (pic_cred_check(what, c.value, err, errcap) != 0) {
            return -1;
        }
        memcpy(buf, c.value, n + 1);
    }
    if (used) {
        cred_choice_name(&c, provider, env, used->name, sizeof used->name);
        (void)snprintf(used->label, sizeof used->label, "%s", c.label);
    }
    return 0;
}

int pic_cred_get(const char *provider, const char *env, const char *literal, char *buf, size_t cap, char *err,
                 size_t errcap) {
    return pic_cred_get_as(provider, env, literal, buf, cap, NULL, err, errcap);
}

int pic_cred_preflight(const char *provider, const char *env, const char *literal, const char *model,
                       const char *label, char *err, size_t errcap) {
    cred_choice c;
    cred_choose_for(provider, env, literal, model, label, &c);
    return cred_preflight_choice(&c, provider, env, err, errcap);
}

int pic_cred_ready(const char *provider, const char *env, const char *literal, char *err, size_t errcap) {
    cred_choice c;
    cred_choose(provider, env, literal, &c);
    if (cred_preflight_choice(&c, provider, env, err, errcap) != 0) {
        return -1;
    }
    if (unlocked || (c.source != PIC_CRED_STORED_KEY && c.source != PIC_CRED_STORED_OAUTH)) {
        return 0;
    }
    switch (unlock(0, err, errcap)) {
    case 0:
    case 1: /* rows but no master key record: the request's own read names the way out */
        return 0;
    default:
        if (!no_terminal) {
            return -1;
        }
        locked_sentence(provider, env, c.source == PIC_CRED_STORED_OAUTH, err, errcap);
        return PIC_CRED_NO_TTY;
    }
}

int pic_cred_needs_unlock(const char *provider, const char *env, const char *literal) {
    pic_cred_source src;
    if (unlocked || !provider || !*provider) {
        return 0;
    }
    src = pic_cred_source_of(provider, env, literal);
    return src == PIC_CRED_STORED_KEY || src == PIC_CRED_STORED_OAUTH; /* the credential in use is in the store */
}

/* ---- handing the key to a child ------------------------------------------ */

int pic_cred_handoff(void) {
    int fds[2];
    ssize_t w;
    if (!unlocked || pipe(fds) != 0) {
        return -1;
    }
    do {
        w = write(fds[1], master, sizeof master);
    } while (w < 0 && errno == EINTR);
    close(fds[1]);
    if (w != (ssize_t)sizeof master) {
        close(fds[0]);
        return -1;
    }
    (void)fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    return fds[0];
}

void pic_cred_adopt(void) {
    const char *v = getenv("PIC_KEY_FD");
    char *end;
    long fd;
    size_t got = 0;
    if (!v) {
        return;
    }
    fd = strtol(v, &end, 10);
    if (*end || fd < 3 || fd > 65535) {
        fd = -1;
    }
    (void)unsetenv("PIC_KEY_FD"); /* frees v */
    if (fd < 0) {
        return;
    }
    while (got < sizeof handed) {
        ssize_t r = read((int)fd, handed + got, sizeof handed - got);
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0) {
            break;
        }
        got += (size_t)r;
    }
    close((int)fd);
    have_handed = got == sizeof handed;
    if (!have_handed) {
        pic_cred_wipe(handed, sizeof handed);
    }
}
