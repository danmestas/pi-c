/* Storage: one libfossil-hosted SQLite database owned by exactly one pic process. */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "libfossil.h"
#include "pic.h"
#include "platform.h"
#include "sqlar.h"

/* Application tables and Fossil repositories share this file; libfossil
 * requires foreign_keys OFF, so pic_check() enforces references by hand. */
static const char schema_sql[] =
    "CREATE TABLE IF NOT EXISTS pic_meta(key TEXT PRIMARY KEY, value TEXT NOT NULL);"
    "CREATE TABLE IF NOT EXISTS pic_submission("
    "  id INTEGER PRIMARY KEY,"
    "  request_key TEXT NOT NULL UNIQUE,"
    "  content TEXT NOT NULL,"
    "  status TEXT NOT NULL CHECK(status IN ('admitted','answered','failed','stopped')),"
    "  error TEXT,"
    "  session_id TEXT,"
    /* stopped: ended cleanly before its answer, for stop_reason (request_cap:
     * it would have sent more than max_requests provider requests). trial:
     * the benchmark arm it ran under (pic --trial), NULL when unset. */
    "  stop_reason TEXT,"
    "  trial TEXT,"
    "  max_requests INTEGER,"
    /* The model ("provider/id") and thinking level it was admitted with,
     * which it finishes with whoever runs it; NULL: the runner's. */
    "  model TEXT,"
    "  thinking TEXT);"
    /* A conversation: a path through the tree of entries, ending at its head.
     * Its opening system prompt and tools are frozen at its first request;
     * instructions_hash fingerprints the project instructions it last saw. */
    "CREATE TABLE IF NOT EXISTS pic_session("
    "  id TEXT PRIMARY KEY,"
    "  name TEXT,"
    "  created_ms INTEGER NOT NULL,"
    "  updated_ms INTEGER NOT NULL,"
    "  head_seq INTEGER,"
    "  forked_from TEXT,"
    "  system_prompt TEXT,"
    "  tools TEXT,"
    "  instructions_hash TEXT,"
    "  compact_requested TEXT);" /* pic compact: NULL, or its instructions ("" for none) */
    /* user: the text; tool_result: the tool's output; assistant and answer:
     * Pi's neutral content array in body, the provider's content verbatim in
     * native, and the reply's origin (provider, api, model). */
    "CREATE TABLE IF NOT EXISTS pic_entry("
    "  seq INTEGER PRIMARY KEY,"
    "  submission_id INTEGER NOT NULL,"
    "  kind TEXT NOT NULL CHECK(kind IN ('user','assistant','tool_result','answer','instructions','compaction','hook',"
    "   'branch_summary')),"
    "  body TEXT NOT NULL,"
    "  effect_id INTEGER,"
    "  native TEXT,"
    "  provider TEXT,"
    "  api TEXT,"
    "  model TEXT,"
    "  parent_seq INTEGER,"
    "  created_ms INTEGER,"
    /* compaction: body is the summary, native the files read and modified;
     * first_kept_seq is the first entry still sent verbatim after it. */
    "  first_kept_seq INTEGER,"
    "  tokens_before INTEGER,"
    /* branch_summary (Pi's, made when /tree leaves a branch): body is the
     * summary, native the files read and modified; it follows the entry it
     * was made at (parent_seq) and belongs to that entry's request, though
     * only the conversation it starts has it on its path. from_seq is the
     * head of the conversation it summarized (Pi's fromId). A compaction
     * made outside a turn (Pi's compact command over RPC), and the
     * instructions it carries over, also name the head they followed in
     * from_seq: they belong to the conversation's latest request, after its
     * end, as a branch summary does. */
    "  from_seq INTEGER);"
    /* A tool call's result entry, found by its effect. */
    "CREATE INDEX IF NOT EXISTS pic_entry_effect ON pic_entry(effect_id);"
    /* One row per tool call; an assistant entry may carry several. */
    "CREATE TABLE IF NOT EXISTS pic_effect("
    "  id INTEGER PRIMARY KEY,"
    "  entry_seq INTEGER NOT NULL,"
    "  ordinal INTEGER NOT NULL,"
    "  call_id TEXT NOT NULL,"
    "  tool TEXT NOT NULL,"
    "  input TEXT NOT NULL,"
    "  replay_safe INTEGER NOT NULL CHECK(replay_safe IN (0,1)),"
    "  state TEXT NOT NULL CHECK(state IN ('intent','started','done','unknown','skipped')),"
    "  result TEXT,"
    "  is_error INTEGER NOT NULL DEFAULT 0 CHECK(is_error IN (0,1)),"
    /* Bytes a replay-safe tool will write, journaled with "started" so a
     * replay after a crash writes the same bytes. */
    "  plan BLOB,"
    "  UNIQUE(entry_seq, ordinal));"
    /* One row per provider request. A request costs money but changes nothing
     * outside pic, so an interrupted one is failed and asked again. */
    /* The full output of a truncated bash result, by effect; sqlar rule. */
    "CREATE TABLE IF NOT EXISTS pic_output(effect_id INTEGER PRIMARY KEY, sz INTEGER NOT NULL, data BLOB NOT NULL);"
    "CREATE TABLE IF NOT EXISTS pic_generation("
    "  id INTEGER PRIMARY KEY,"
    "  submission_id INTEGER NOT NULL,"
    "  turn INTEGER NOT NULL,"
    "  attempt INTEGER NOT NULL,"
    "  state TEXT NOT NULL CHECK(state IN ('started','done','failed')),"
    "  entry_seq INTEGER,"
    "  stop_reason TEXT,"
    "  usage TEXT,"
    "  request_id TEXT,"
    "  error TEXT,"
    /* compaction: a summary request made before the reply of that turn;
     * branch_summary: one made when /tree left a branch, by the request of
     * the entry it was made at, turn numbering that request's branch
     * summaries (1, 2, ...) and attempt its tries at one. */
    "  purpose TEXT NOT NULL DEFAULT 'reply' CHECK(purpose IN ('reply','compaction','branch_summary')),"
    /* compaction: why (manual, threshold, lapse) and the context's tokens
     * then; lapse: the seconds since the conversation's last reply. */
    "  reason TEXT,"
    "  idle_seconds INTEGER,"
    "  context_tokens INTEGER,"
    "  UNIQUE(submission_id, purpose, turn, attempt));"
    /* Steering and follow-up messages (Pi's steer and follow_up), journaled
     * as they arrive. submission_id is the request that holds it (always an
     * admitted one while queued); a delivered message became the user entry
     * entry_seq of that request: after a turn's tool results (steer), or its
     * first entries (the queue of the answered request before it). returned:
     * its request failed or was cancelled, so it was never run. */
    "CREATE TABLE IF NOT EXISTS pic_queued("
    "  id INTEGER PRIMARY KEY,"
    "  session_id TEXT NOT NULL,"
    "  submission_id INTEGER NOT NULL,"
    "  kind TEXT NOT NULL CHECK(kind IN ('steer','follow_up')),"
    "  text TEXT NOT NULL,"
    "  state TEXT NOT NULL CHECK(state IN ('queued','delivered','cleared','returned')),"
    "  entry_seq INTEGER UNIQUE,"
    "  created_ms INTEGER NOT NULL);"
    /* Image bytes, once per distinct content (hash: SHA3-256 of the bytes,
     * hex); sqlar rule: data is deflated only when that is smaller, raw when
     * sz is its length. mime is the type sniffed from the bytes (never a
     * declared one), width and height its header's. data is NULL once
     * pruned (pic_prune); the rest stays. */
    "CREATE TABLE IF NOT EXISTS pic_image("
    "  hash TEXT PRIMARY KEY,"
    "  mime TEXT NOT NULL,"
    "  width INTEGER NOT NULL,"
    "  height INTEGER NOT NULL,"
    "  sz INTEGER NOT NULL,"
    "  data BLOB);"
    /* The images of a user or tool_result entry, or of a queued message, in
     * order after its text (Pi's content: the text, then each image). A
     * delivered message's images are copied to its entry. */
    "CREATE TABLE IF NOT EXISTS pic_attachment("
    "  id INTEGER PRIMARY KEY,"
    "  entry_seq INTEGER,"
    "  queued_id INTEGER,"
    "  ordinal INTEGER NOT NULL,"
    "  image TEXT NOT NULL,"
    "  CHECK((entry_seq IS NULL) != (queued_id IS NULL)),"
    "  UNIQUE(entry_seq, ordinal),"
    "  UNIQUE(queued_id, ordinal));"
    /* A command the user ran (Pi's bashExecution message): the user entry
     * entry_seq of its own already-answered request carries Pi's text for the
     * model in body; this row keeps the parts. exclude: "!!", never sent to
     * the model. full: the whole output when it was cut (read pic:bash/SEQ). */
    "CREATE TABLE IF NOT EXISTS pic_bash("
    "  entry_seq INTEGER PRIMARY KEY,"
    "  command TEXT NOT NULL,"
    "  output TEXT NOT NULL,"
    "  exit_code INTEGER,"
    "  cancelled INTEGER NOT NULL CHECK(cancelled IN (0,1)),"
    "  truncated INTEGER NOT NULL CHECK(truncated IN (0,1)),"
    "  exclude INTEGER NOT NULL CHECK(exclude IN (0,1)),"
    "  full_sz INTEGER,"
    "  full BLOB);"
    /* One row per hook command run (hooks.h), journaled as started before
     * the command runs and done after, as an unsafe effect is: a run a crash
     * interrupted is never run again, and its event's safe default applies.
     * A row with no command marks a firing where none matched. ref is what
     * it ran for: the effect (PreToolUse, PostToolUse), the reply entry
     * (Stop), the compaction entry (SessionStart after one), the turn
     * (PreCompact) or the queued message (UserPromptSubmit for a steer or
     * follow-up). owner is the pic process (or terminal) whose conversation
     * it is. A UserPromptSubmit context belongs to the request its prompt
     * became (submission_id; none while it is not admitted); context and
     * PostToolUse feedback are pending until they become hook entry entry_seq.
     * A row in state pending (no command; ref the queued message) is a steer
     * or follow-up queued before its prompt hooks ran: they run before it can
     * be delivered, after a crash too (pic_hooks_run_pending). */
    "CREATE TABLE IF NOT EXISTS pic_hook_run("
    "  id INTEGER PRIMARY KEY,"
    "  event TEXT NOT NULL,"
    "  session_id TEXT,"
    "  submission_id INTEGER,"
    "  ref INTEGER,"
    "  owner TEXT,"
    "  command TEXT,"
    "  exit_code INTEGER,"
    "  duration_ms INTEGER,"
    "  error TEXT,"
    "  outcome TEXT CHECK(outcome IN ('allow','ask','deny','block')),"
    "  reason TEXT,"
    "  context TEXT,"
    "  entry_seq INTEGER,"
    "  created_ms INTEGER NOT NULL,"
    "  state TEXT NOT NULL DEFAULT 'done' CHECK(state IN ('started','done','interrupted','pending')));";

/* Links every new entry into its conversation: its parent is the session's
 * head, and the head moves to it. Run inside the inserting transaction, so
 * the tree is consistent on every path, recovery and cancel included. */
static const char link_sql[] =
    "CREATE TRIGGER IF NOT EXISTS pic_entry_link AFTER INSERT ON pic_entry WHEN NEW.parent_seq IS NULL BEGIN"
    "  UPDATE pic_entry SET parent_seq = (SELECT s.head_seq FROM pic_session s JOIN pic_submission u"
    "    ON u.session_id = s.id WHERE u.id = NEW.submission_id),"
    "    created_ms = coalesce(NEW.created_ms, CAST(unixepoch('subsec') * 1000 AS INTEGER)) WHERE seq = NEW.seq;"
    "  UPDATE pic_session SET head_seq = NEW.seq, updated_ms = CAST(unixepoch('subsec') * 1000 AS INTEGER)"
    "    WHERE id = (SELECT session_id FROM pic_submission WHERE id = NEW.submission_id);"
    "END;";

static void sha3_fn(sqlite3_context *ctx, int argc, sqlite3_value **argv);

static int fail(pic_store *s, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(s->err, sizeof s->err, fmt, ap);
    va_end(ap);
    return -1;
}

int pic_exec(pic_store *s, const char *sql) {
    char *msg = NULL;
    if (sqlite3_exec(s->db, sql, NULL, NULL, &msg) != SQLITE_OK) {
        int rc = fail(s, "sql: %s", msg ? msg : sqlite3_errmsg(s->db));
        sqlite3_free(msg);
        return rc;
    }
    return 0;
}

int pic_begin(pic_store *s) { return pic_exec(s, "BEGIN IMMEDIATE"); }
int pic_commit(pic_store *s) { return pic_exec(s, "COMMIT"); }

void pic_rollback(pic_store *s) {
    if (!sqlite3_get_autocommit(s->db)) {
        (void)sqlite3_exec(s->db, "ROLLBACK", NULL, NULL, NULL);
    }
}

/* A second pic process is refused, not queued. The lock is released by the
 * kernel when its holders exit or crash. A running command's supervisor holds it
 * too, so a restarted pic waits (briefly) until that cleanup is over. The path
 * lock alone can be bypassed with a symlink or hardlink; SQLite's exclusive
 * locking mode, set at open, fences on the file itself. */
static int take_lock(pic_store *s, const char *db_path) {
    char path[4096];
    int n = snprintf(path, sizeof path, "%s.pic-lock", db_path);
    if (n < 0 || (size_t)n >= sizeof path) {
        return fail(s, "database path too long");
    }
    for (int tries = 0; (s->lock_fd = pic_platform_get()->lock(path)) < 0; tries++) {
        if (s->lock_fd == -1) {
            return fail(s, "cannot open lock %s: %s", path, strerror(errno));
        }
        if (errno != EWOULDBLOCK || tries >= 20) {
            return fail(s, "database is owned by another pic process");
        }
        (void)usleep(50000);
    }
    return 0;
}

/* Brings an older journal up to the current schema inside the open
 * transaction, so a crash leaves it either untouched or fully migrated.
 * Version 3 kept only the Anthropic content of each reply: it becomes the
 * native form, its neutral form is derived, and its origin is anthropic with
 * the model unknown, so any model is sent it converted, never verbatim. */
static int migrate_from_3(pic_store *s) {
    sqlite3_stmt *q = NULL;
    if (pic_exec(s, "ALTER TABLE pic_entry ADD COLUMN native TEXT;"
                    "ALTER TABLE pic_entry ADD COLUMN provider TEXT;"
                    "ALTER TABLE pic_entry ADD COLUMN api TEXT;"
                    "ALTER TABLE pic_entry ADD COLUMN model TEXT;"
                    "UPDATE pic_entry SET native=body, provider='anthropic', api='anthropic-messages', model='unknown'"
                    " WHERE kind IN ('assistant','answer');") != 0) {
        return -1;
    }
    /* The neutral form, derived as the Anthropic adapter derives it now. */
    if (sqlite3_prepare_v2(s->db, "SELECT seq, native FROM pic_entry WHERE kind IN ('assistant','answer')", -1, &q,
                           NULL) != SQLITE_OK) {
        return fail(s, "sql: %s", sqlite3_errmsg(s->db));
    }
    while (sqlite3_step(q) == SQLITE_ROW) {
        sqlite3_int64 seq = sqlite3_column_int64(q, 0);
        char *neutral = pic_neutral_from_anthropic(s->db, (const char *)sqlite3_column_text(q, 1));
        sqlite3_stmt *u = NULL;
        int ok = neutral && sqlite3_prepare_v2(s->db, "UPDATE pic_entry SET body=? WHERE seq=?", -1, &u, NULL) == SQLITE_OK;
        if (ok) {
            sqlite3_bind_text(u, 1, neutral, -1, SQLITE_STATIC);
            sqlite3_bind_int64(u, 2, seq);
            ok = sqlite3_step(u) == SQLITE_DONE;
        }
        sqlite3_finalize(u);
        free(neutral);
        if (!ok) {
            sqlite3_finalize(q);
            return fail(s, "migrating entry %lld: %s", (long long)seq, sqlite3_errmsg(s->db));
        }
    }
    sqlite3_finalize(q);
    return pic_exec(s, "UPDATE pic_generation SET stop_reason=CASE stop_reason WHEN 'end_turn' THEN 'stop'"
                       " WHEN 'stop_sequence' THEN 'stop' WHEN 'max_tokens' THEN 'length' WHEN 'tool_use' THEN 'toolUse'"
                       " WHEN 'pause_turn' THEN 'pause' ELSE stop_reason END;"
                       "UPDATE pic_meta SET value='4' WHERE key='schema_version'");
}

/* Version 4 had no conversations: each submission becomes its own session,
 * its entries chained in order; pic_entry is rebuilt for the new kind and
 * columns (a CHECK constraint cannot be altered). The frozen system prompt
 * is taken at the session's next request. */
static int migrate_from_4(pic_store *s) {
    return pic_exec(
        s, "CREATE TABLE pic_entry_v5(seq INTEGER PRIMARY KEY, submission_id INTEGER NOT NULL,"
           " kind TEXT NOT NULL CHECK(kind IN ('user','assistant','tool_result','answer','instructions')),"
           " body TEXT NOT NULL, effect_id INTEGER, native TEXT, provider TEXT, api TEXT, model TEXT,"
           " parent_seq INTEGER, created_ms INTEGER);"
           "INSERT INTO pic_entry_v5 SELECT seq, submission_id, kind, body, effect_id, native, provider, api, model,"
           " (SELECT max(p.seq) FROM pic_entry p WHERE p.submission_id = e.submission_id AND p.seq < e.seq), NULL"
           " FROM pic_entry e;"
           "DROP TABLE pic_entry;"
           "ALTER TABLE pic_entry_v5 RENAME TO pic_entry;"
           "ALTER TABLE pic_submission ADD COLUMN session_id TEXT;"
           "INSERT INTO pic_session(id, created_ms, updated_ms, head_seq)"
           " SELECT printf('s%07d', id), CAST(unixepoch('subsec') * 1000 AS INTEGER),"
           " CAST(unixepoch('subsec') * 1000 AS INTEGER),"
           " (SELECT max(seq) FROM pic_entry e WHERE e.submission_id = u.id) FROM pic_submission u;"
           "UPDATE pic_submission SET session_id = printf('s%07d', id);"
           "UPDATE pic_meta SET value='5' WHERE key='schema_version'");
}

/* Version 5 had no compaction: pic_entry is rebuilt for the new kind and
 * columns, and sessions gain the on-demand flag. */
static int migrate_from_5(pic_store *s) {
    sqlite3_stmt *q = NULL;
    int has = 0;
    /* A journal older than version 4 got pic_session from the current schema. */
    if (sqlite3_prepare_v2(s->db, "SELECT count(*) FROM pragma_table_info('pic_session') WHERE name = 'compact_requested'",
                           -1, &q, NULL) == SQLITE_OK &&
        sqlite3_step(q) == SQLITE_ROW) {
        has = sqlite3_column_int(q, 0);
    }
    sqlite3_finalize(q);
    if (!has && pic_exec(s, "ALTER TABLE pic_session ADD COLUMN compact_requested TEXT") != 0) {
        return -1;
    }
    return pic_exec(
        s, "CREATE TABLE pic_entry_v6(seq INTEGER PRIMARY KEY, submission_id INTEGER NOT NULL,"
           " kind TEXT NOT NULL CHECK(kind IN ('user','assistant','tool_result','answer','instructions','compaction')),"
           " body TEXT NOT NULL, effect_id INTEGER, native TEXT, provider TEXT, api TEXT, model TEXT,"
           " parent_seq INTEGER, created_ms INTEGER, first_kept_seq INTEGER, tokens_before INTEGER);"
           "INSERT INTO pic_entry_v6 SELECT seq, submission_id, kind, body, effect_id, native, provider, api, model,"
           " parent_seq, created_ms, NULL, NULL FROM pic_entry;"
           "DROP TABLE pic_entry;"
           "ALTER TABLE pic_entry_v6 RENAME TO pic_entry;"
           "CREATE TABLE pic_generation_v6(id INTEGER PRIMARY KEY, submission_id INTEGER NOT NULL, turn INTEGER NOT NULL,"
           " attempt INTEGER NOT NULL, state TEXT NOT NULL CHECK(state IN ('started','done','failed')),"
           " entry_seq INTEGER, stop_reason TEXT, usage TEXT, request_id TEXT, error TEXT,"
           " purpose TEXT NOT NULL DEFAULT 'reply' CHECK(purpose IN ('reply','compaction')),"
           " UNIQUE(submission_id, purpose, turn, attempt));"
           "INSERT INTO pic_generation_v6 SELECT id, submission_id, turn, attempt, state, entry_seq, stop_reason, usage,"
           " request_id, error, 'reply' FROM pic_generation;"
           "DROP TABLE pic_generation;"
           "ALTER TABLE pic_generation_v6 RENAME TO pic_generation;"
           "UPDATE pic_meta SET value='6' WHERE key='schema_version'");
}

/* Version 6 is unchanged in shape; it fills in the times older versions
 * never wrote. An entry without a time takes its request's start, which an
 * ask key records (ask-SECONDS-NANOSECONDS-PID); a session takes its first
 * entry's time when that is earlier (version 4's migration stamped sessions
 * with the time it ran). */
static int migrate_from_6(pic_store *s) {
    return pic_exec(
        s, "UPDATE pic_entry SET created_ms = (SELECT"
           " CAST(substr(u.request_key, 5, instr(substr(u.request_key, 5), '-') - 1) AS INTEGER) * 1000"
           " + CAST(substr(u.request_key, 5 + instr(substr(u.request_key, 5), '-'), 3) AS INTEGER)"
           " FROM pic_submission u WHERE u.id = pic_entry.submission_id"
           " AND u.request_key GLOB 'ask-[0-9]*-[0-9][0-9][0-9][0-9][0-9][0-9][0-9][0-9][0-9]-*')"
           " WHERE created_ms IS NULL;"
           "UPDATE pic_session SET created_ms = min(created_ms, coalesce((SELECT min(e.created_ms) FROM pic_entry e"
           " JOIN pic_submission u ON u.id = e.submission_id WHERE u.session_id = pic_session.id), created_ms));"
           "UPDATE pic_meta SET value='7' WHERE key='schema_version'");
}

/* Version 7 had no queue of steering and follow-up messages; the schema
 * above has just created it, empty. */
static int migrate_from_7(pic_store *s) { return pic_exec(s, "UPDATE pic_meta SET value='8' WHERE key='schema_version'"); }

/* Version 8 had no images; the schema above has just created their tables,
 * empty. */
static int migrate_from_8(pic_store *s) { return pic_exec(s, "UPDATE pic_meta SET value='9' WHERE key='schema_version'"); }

/* Version 9 kept no image sizes and could not prune: pic_image is rebuilt
 * with each image's header read again (one that no longer passes is
 * pruned) and its type the sniffed one. */
static int migrate_from_9(pic_store *s) {
    sqlite3_stmt *q = NULL, *put = NULL;
    int rc = 0;
    if (pic_exec(s, "CREATE TABLE pic_image_v10(hash TEXT PRIMARY KEY, mime TEXT NOT NULL, width INTEGER NOT NULL,"
                    " height INTEGER NOT NULL, sz INTEGER NOT NULL, data BLOB)") != 0) {
        return -1;
    }
    if (sqlite3_prepare_v2(s->db, "SELECT hash, mime, sz, data, sqlar_uncompress(data, sz) FROM pic_image", -1, &q, NULL) !=
            SQLITE_OK ||
        sqlite3_prepare_v2(s->db, "INSERT INTO pic_image_v10 VALUES(?1, ?2, ?3, ?4, ?5, ?6)", -1, &put, NULL) != SQLITE_OK) {
        sqlite3_finalize(q);
        return fail(s, "sql: %s", sqlite3_errmsg(s->db));
    }
    while (rc == 0 && sqlite3_step(q) == SQLITE_ROW) {
        pic_image img = {NULL, sqlite3_column_blob(q, 4), (size_t)sqlite3_column_bytes(q, 4), 0, 0};
        int ok = img.data && pic_image_inspect(&img, NULL, NULL, 0) == PIC_IMAGE_OK && pic_image_inline_mime(img.mime);
        sqlite3_bind_value(put, 1, sqlite3_column_value(q, 0));
        if (ok) {
            sqlite3_bind_text(put, 2, img.mime, -1, SQLITE_STATIC);
        } else {
            sqlite3_bind_value(put, 2, sqlite3_column_value(q, 1));
        }
        sqlite3_bind_int64(put, 3, ok ? img.width : 0);
        sqlite3_bind_int64(put, 4, ok ? img.height : 0);
        sqlite3_bind_value(put, 5, sqlite3_column_value(q, 2));
        if (ok) {
            sqlite3_bind_value(put, 6, sqlite3_column_value(q, 3));
        } else {
            sqlite3_bind_null(put, 6);
        }
        rc = sqlite3_step(put) == SQLITE_DONE ? 0 : fail(s, "migrating images: %s", sqlite3_errmsg(s->db));
        sqlite3_reset(put);
    }
    sqlite3_finalize(q);
    sqlite3_finalize(put);
    return rc != 0 ? -1
                   : pic_exec(s, "DROP TABLE pic_image; ALTER TABLE pic_image_v10 RENAME TO pic_image;"
                                 "UPDATE pic_meta SET value='10' WHERE key='schema_version'");
}

/* Version 10 had no hooks: pic_entry is rebuilt for the hook kind; the
 * schema above has just created pic_hook_run, empty. */
static int migrate_from_10(pic_store *s) {
    return pic_exec(
        s, "CREATE TABLE pic_entry_v11(seq INTEGER PRIMARY KEY, submission_id INTEGER NOT NULL,"
           " kind TEXT NOT NULL CHECK(kind IN ('user','assistant','tool_result','answer','instructions','compaction','hook')),"
           " body TEXT NOT NULL, effect_id INTEGER, native TEXT, provider TEXT, api TEXT, model TEXT,"
           " parent_seq INTEGER, created_ms INTEGER, first_kept_seq INTEGER, tokens_before INTEGER);"
           "INSERT INTO pic_entry_v11 SELECT seq, submission_id, kind, body, effect_id, native, provider, api, model,"
           " parent_seq, created_ms, first_kept_seq, tokens_before FROM pic_entry;"
           "DROP TABLE pic_entry;"
           "ALTER TABLE pic_entry_v11 RENAME TO pic_entry;"
           "UPDATE pic_meta SET value='11' WHERE key='schema_version'");
}

static int has_column(pic_store *s, const char *table, const char *column) {
    sqlite3_stmt *q = NULL;
    int has = 0;
    if (sqlite3_prepare_v2(s->db, "SELECT count(*) FROM pragma_table_info(?1) WHERE name = ?2", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, table, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 2, column, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            has = sqlite3_column_int(q, 0);
        }
    }
    sqlite3_finalize(q);
    return has;
}

/* Version 11 had no stopped requests, trial labels, request caps or
 * compaction reasons: pic_submission is rebuilt for the new status (a CHECK
 * constraint cannot be altered); the rest are new columns, NULL in old rows.
 * A table the schema above created has them already. */
static int migrate_from_11(pic_store *s) {
    if (!has_column(s, "pic_submission", "trial") &&
        pic_exec(s, "DROP TRIGGER IF EXISTS pic_entry_link;" /* it names pic_submission; open makes it again */
                    "CREATE TABLE pic_submission_v12(id INTEGER PRIMARY KEY, request_key TEXT NOT NULL UNIQUE,"
                    " content TEXT NOT NULL, status TEXT NOT NULL CHECK(status IN ('admitted','answered','failed','stopped')),"
                    " error TEXT, session_id TEXT, stop_reason TEXT, trial TEXT, max_requests INTEGER);"
                    "INSERT INTO pic_submission_v12(id, request_key, content, status, error, session_id)"
                    " SELECT id, request_key, content, status, error, session_id FROM pic_submission;"
                    "DROP TABLE pic_submission;"
                    "ALTER TABLE pic_submission_v12 RENAME TO pic_submission") != 0) {
        return -1;
    }
    if (!has_column(s, "pic_generation", "reason") &&
        pic_exec(s, "ALTER TABLE pic_generation ADD COLUMN reason TEXT;"
                    "ALTER TABLE pic_generation ADD COLUMN idle_seconds INTEGER;"
                    "ALTER TABLE pic_generation ADD COLUMN context_tokens INTEGER") != 0) {
        return -1;
    }
    return pic_exec(s, "UPDATE pic_meta SET value='12' WHERE key='schema_version'");
}

/* Version 12 had no branch summaries: pic_entry and pic_generation are
 * rebuilt for the new kind, column and purpose (a CHECK constraint cannot be
 * altered). The link trigger names pic_entry; open makes it again. */
static int migrate_from_12(pic_store *s) {
    return pic_exec(
        s, "DROP TRIGGER IF EXISTS pic_entry_link;"
           "CREATE TABLE pic_entry_v13(seq INTEGER PRIMARY KEY, submission_id INTEGER NOT NULL,"
           " kind TEXT NOT NULL CHECK(kind IN ('user','assistant','tool_result','answer','instructions','compaction','hook',"
           " 'branch_summary')),"
           " body TEXT NOT NULL, effect_id INTEGER, native TEXT, provider TEXT, api TEXT, model TEXT,"
           " parent_seq INTEGER, created_ms INTEGER, first_kept_seq INTEGER, tokens_before INTEGER, from_seq INTEGER);"
           "INSERT INTO pic_entry_v13 SELECT seq, submission_id, kind, body, effect_id, native, provider, api, model,"
           " parent_seq, created_ms, first_kept_seq, tokens_before, NULL FROM pic_entry;"
           "DROP TABLE pic_entry;"
           "ALTER TABLE pic_entry_v13 RENAME TO pic_entry;"
           "CREATE TABLE pic_generation_v13(id INTEGER PRIMARY KEY, submission_id INTEGER NOT NULL, turn INTEGER NOT NULL,"
           " attempt INTEGER NOT NULL, state TEXT NOT NULL CHECK(state IN ('started','done','failed')),"
           " entry_seq INTEGER, stop_reason TEXT, usage TEXT, request_id TEXT, error TEXT,"
           " purpose TEXT NOT NULL DEFAULT 'reply' CHECK(purpose IN ('reply','compaction','branch_summary')),"
           " reason TEXT, idle_seconds INTEGER, context_tokens INTEGER,"
           " UNIQUE(submission_id, purpose, turn, attempt));"
           "INSERT INTO pic_generation_v13 SELECT id, submission_id, turn, attempt, state, entry_seq, stop_reason, usage,"
           " request_id, error, purpose, reason, idle_seconds, context_tokens FROM pic_generation;"
           "DROP TABLE pic_generation;"
           "ALTER TABLE pic_generation_v13 RENAME TO pic_generation;"
           "UPDATE pic_meta SET value='13' WHERE key='schema_version'");
}

/* Version 13 had no index of result entries by effect (version 14 added it). */
static int migrate_from_13(pic_store *s) {
    return pic_exec(s, "CREATE INDEX IF NOT EXISTS pic_entry_effect ON pic_entry(effect_id);"
                       "UPDATE pic_meta SET value='14' WHERE key='schema_version'");
}

/* Version 14 did not keep the model a request was admitted with. Both of
 * 15's changes apply here, each only if missing, so a journal that reached
 * 14 either way (with or without the index) arrives the same. */
static int migrate_from_14(pic_store *s) {
    if (!has_column(s, "pic_submission", "model") &&
        pic_exec(s, "ALTER TABLE pic_submission ADD COLUMN model TEXT;"
                    "ALTER TABLE pic_submission ADD COLUMN thinking TEXT") != 0) {
        return -1;
    }
    return pic_exec(s, "CREATE INDEX IF NOT EXISTS pic_entry_effect ON pic_entry(effect_id);"
                       "UPDATE pic_meta SET value='15' WHERE key='schema_version'");
}

/* Steps an older journal up to the current version, one version at a time. */
static int migrate(pic_store *s) {
    for (;;) {
        sqlite3_stmt *q = NULL;
        char version[16] = "";
        int rc;
        if (sqlite3_prepare_v2(s->db, "SELECT value FROM pic_meta WHERE key='schema_version'", -1, &q, NULL) != SQLITE_OK) {
            return fail(s, "sql: %s", sqlite3_errmsg(s->db));
        }
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
            (void)snprintf(version, sizeof version, "%s", (const char *)sqlite3_column_text(q, 0));
        }
        sqlite3_finalize(q);
        if (strcmp(version, "3") == 0) {
            rc = migrate_from_3(s);
        } else if (strcmp(version, "4") == 0) {
            rc = migrate_from_4(s);
        } else if (strcmp(version, "5") == 0) {
            rc = migrate_from_5(s);
        } else if (strcmp(version, "6") == 0) {
            rc = migrate_from_6(s);
        } else if (strcmp(version, "7") == 0) {
            rc = migrate_from_7(s);
        } else if (strcmp(version, "8") == 0) {
            rc = migrate_from_8(s);
        } else if (strcmp(version, "9") == 0) {
            rc = migrate_from_9(s);
        } else if (strcmp(version, "10") == 0) {
            rc = migrate_from_10(s);
        } else if (strcmp(version, "11") == 0) {
            rc = migrate_from_11(s);
        } else if (strcmp(version, "12") == 0) {
            rc = migrate_from_12(s);
        } else if (strcmp(version, "13") == 0) {
            rc = migrate_from_13(s);
        } else if (strcmp(version, "14") == 0) {
            rc = migrate_from_14(s);
        } else {
            return 0; /* new, current, or a version schema_version_ok refuses */
        }
        if (rc != 0) {
            return -1;
        }
    }
}

static int schema_version_ok(pic_store *s) {
    sqlite3_stmt *q = NULL;
    int rc = 0;
    if (sqlite3_prepare_v2(s->db, "SELECT value FROM pic_meta WHERE key='schema_version'", -1, &q,
                           NULL) != SQLITE_OK) {
        return fail(s, "sql: %s", sqlite3_errmsg(s->db));
    }
    if (sqlite3_step(q) == SQLITE_ROW) {
        const char *v = (const char *)sqlite3_column_text(q, 0);
        if (!v || strcmp(v, PIC_SCHEMA_VERSION) != 0) {
            rc = fail(s, "unsupported schema version %s", v ? v : "(null)");
        }
    }
    sqlite3_finalize(q);
    return rc;
}

int pic_open(pic_store *s, const char *db_path) {
    char *msg = NULL;
    memset(s, 0, sizeof *s);
    s->lock_fd = -1;
    if (take_lock(s, db_path) != 0) {
        return -1;
    }
    if (sqlite3_open_v2(db_path, &s->db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, pic_platform_get()->vfs) !=
        SQLITE_OK) {
        return fail(s, "cannot open %s: %s", db_path, s->db ? sqlite3_errmsg(s->db) : "no memory");
    }
    /* Per connection, not process-global, so other SQLite users are unaffected. */
    if (fsl_sqlext_init(s->db, &msg, NULL) != SQLITE_OK) {
        int rc = fail(s, "libfossil extension: %s", msg ? msg : "failed");
        sqlite3_free(msg);
        return rc;
    }
    if (pic_sqlar_register(s->db) != 0) {
        return fail(s, "cannot register sqlar functions: %s", sqlite3_errmsg(s->db));
    }
    if (sqlite3_create_function(s->db, "pic_sha3", 1, SQLITE_UTF8 | SQLITE_DETERMINISTIC, NULL, sha3_fn, NULL, NULL) !=
        SQLITE_OK) {
        return fail(s, "cannot register pic_sha3: %s", sqlite3_errmsg(s->db));
    }
    if (pic_transform_register(s->db) != 0) {
        return fail(s, "cannot register pic_norm_id: %s", sqlite3_errmsg(s->db));
    }
    /* Exclusive locking means the only possible busy holder is another owner;
     * waiting would only turn "refused" into "queued". */
    sqlite3_busy_timeout(s->db, 0);
    if (pic_exec(s, "PRAGMA locking_mode=EXCLUSIVE; PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL;"
                    "PRAGMA fullfsync=ON; PRAGMA foreign_keys=OFF") != 0 ||
        pic_begin(s) != 0) {
        if (sqlite3_errcode(s->db) == SQLITE_BUSY) {
            return fail(s, "database is owned by another pic process");
        }
        return -1;
    }
    if (pic_exec(s, schema_sql) != 0 || migrate(s) != 0 || pic_exec(s, link_sql) != 0 ||
        pic_exec(s, "INSERT OR IGNORE INTO pic_meta(key,value) VALUES('schema_version','" PIC_SCHEMA_VERSION "')") != 0 ||
        schema_version_ok(s) != 0 || pic_commit(s) != 0) {
        pic_rollback(s);
        return -1;
    }
    if (pic_recover(s) != 0 || pic_check(s) != 0) {
        return -1;
    }
    /* Image retention, at most hourly, in its own transaction; a failure
     * here leaves the journal as it was and is not one of open's. */
    {
        sqlite3_stmt *q = NULL;
        long long last = 0, now = (long long)(pic_platform_get()->wall_ns() / 1000000), count, bytes;
        if (sqlite3_prepare_v2(s->db, "SELECT CAST(value AS INTEGER) FROM pic_meta WHERE key = 'last_prune_ms'", -1, &q, NULL) ==
                SQLITE_OK &&
            sqlite3_step(q) == SQLITE_ROW) {
            last = sqlite3_column_int64(q, 0);
        }
        sqlite3_finalize(q);
        if (now - last >= 3600000LL || now < last) {
            (void)pic_prune(s, 0, &count, &bytes);
            s->err[0] = '\0';
        }
    }
    return 0;
}

void pic_close(pic_store *s) {
    if (s->db) {
        sqlite3_close(s->db);
        s->db = NULL;
    }
    if (s->lock_fd >= 0) {
        pic_platform_get()->unlock(s->lock_fd);
        s->lock_fd = -1;
    }
}

#define STR_(x) #x
#define STR(x) STR_(x)

/* Each query returns a count of violating rows; any nonzero count is corruption. */
static const struct {
    const char *name;
    const char *sql;
} invariants[] = {
    {"entry sequence has gaps", "SELECT (SELECT count(*) FROM pic_entry) != coalesce((SELECT max(seq) FROM pic_entry), 0)"},
    {"entry without submission", "SELECT count(*) FROM pic_entry e WHERE NOT EXISTS (SELECT 1 FROM pic_submission s WHERE s.id=e.submission_id)"},
    {"submission whose first entry is not its user entry",
     "SELECT count(*) FROM pic_submission s WHERE coalesce((SELECT kind FROM pic_entry e WHERE e.submission_id=s.id ORDER BY seq LIMIT 1), '') != 'user'"},
    /* A request's later user entries are steering or follow-ups delivered into it. */
    {"user entry after the first that is not a delivered message",
     "SELECT count(*) FROM pic_entry e WHERE e.kind='user' AND e.seq != (SELECT min(x.seq) FROM pic_entry x WHERE x.submission_id=e.submission_id)"
     " AND NOT EXISTS (SELECT 1 FROM pic_queued q WHERE q.entry_seq=e.seq)"},
    {"queued message without its session or request",
     "SELECT count(*) FROM pic_queued q WHERE NOT EXISTS (SELECT 1 FROM pic_submission u WHERE u.id=q.submission_id AND u.session_id=q.session_id)"},
    {"delivered message without its user entry, or another with one",
     "SELECT count(*) FROM pic_queued q WHERE (q.state='delivered') != (q.entry_seq IS NOT NULL) OR (q.entry_seq IS NOT NULL AND NOT EXISTS"
     " (SELECT 1 FROM pic_entry e JOIN pic_submission u ON u.id=e.submission_id WHERE e.seq=q.entry_seq AND e.kind='user'"
     " AND e.body=q.text AND u.session_id=q.session_id))"},
    {"queued message held by a finished request",
     "SELECT count(*) FROM pic_queued q JOIN pic_submission u ON u.id=q.submission_id WHERE q.state='queued' AND u.status != 'admitted'"},
    {"delivered message not in the request that holds it",
     "SELECT count(*) FROM pic_queued q JOIN pic_entry e ON e.seq=q.entry_seq WHERE e.submission_id != q.submission_id"},
    /* CROSS JOIN keeps the few delivered messages outermost: from the tool
     * results, the check is quadratic in a long conversation. */
    {"delivered message before a tool result of its turn",
     "SELECT count(*) FROM pic_queued q CROSS JOIN pic_entry m ON m.seq=q.entry_seq JOIN pic_entry r ON r.submission_id=m.submission_id"
     " AND r.kind='tool_result' AND r.seq > m.seq JOIN pic_effect f ON f.id=r.effect_id WHERE f.entry_seq < m.seq"},
    {"effect not owned by an assistant entry",
     "SELECT count(*) FROM pic_effect f WHERE NOT EXISTS (SELECT 1 FROM pic_entry e WHERE e.seq=f.entry_seq AND e.kind='assistant')"},
    {"effect ordinals not 0..n-1 per assistant entry",
     "SELECT count(*) FROM (SELECT entry_seq FROM pic_effect GROUP BY entry_seq HAVING min(ordinal) != 0 OR max(ordinal) != count(*) - 1)"},
    {"effect left started", "SELECT count(*) FROM pic_effect WHERE state='started'"},
    {"submission without a session",
     "SELECT count(*) FROM pic_submission u WHERE NOT EXISTS (SELECT 1 FROM pic_session s WHERE s.id = u.session_id)"},
    {"session head missing",
     "SELECT count(*) FROM pic_session s WHERE s.head_seq IS NOT NULL AND NOT EXISTS (SELECT 1 FROM pic_entry e WHERE e.seq = s.head_seq)"},
    {"entry parent missing or not earlier",
     "SELECT count(*) FROM pic_entry e WHERE e.parent_seq IS NOT NULL AND (e.parent_seq >= e.seq OR NOT EXISTS"
     " (SELECT 1 FROM pic_entry p WHERE p.seq = e.parent_seq))"},
    {"a submission's entries are not one chain",
     "SELECT count(*) FROM pic_entry e WHERE e.from_seq IS NULL AND e.seq != (SELECT min(x.seq) FROM pic_entry x"
     " WHERE x.submission_id=e.submission_id) AND e.parent_seq IS NOT (SELECT max(p.seq) FROM pic_entry p"
     " WHERE p.submission_id = e.submission_id AND p.seq < e.seq AND p.from_seq IS NULL)"},
    /* Made outside a turn (Pi's compact command): a compaction, and the
     * instructions it carries over, after the head they name. */
    {"entry made outside a turn that is not a compaction or its instructions, or not after the head it names",
     "SELECT count(*) FROM pic_entry e WHERE e.from_seq IS NOT NULL AND e.kind != 'branch_summary' AND (e.kind NOT IN"
     " ('compaction','instructions') OR e.parent_seq IS NULL OR e.parent_seq < e.from_seq)"},
    {"branch summary not after an entry of its request, or without where it came from",
     "SELECT count(*) FROM pic_entry e WHERE e.kind = 'branch_summary' AND (e.from_seq IS NULL OR NOT EXISTS"
     " (SELECT 1 FROM pic_entry p WHERE p.seq = e.parent_seq AND p.submission_id = e.submission_id AND p.kind != 'branch_summary'))"},
    {"more than one unfinished submission in a session",
     "SELECT count(*) FROM (SELECT session_id FROM pic_submission WHERE status = 'admitted' GROUP BY session_id HAVING count(*) > 1)"},
    {"assistant or answer entry without its origin or both forms",
     "SELECT count(*) FROM pic_entry WHERE kind IN ('assistant','answer') AND (native IS NULL OR provider IS NULL"
     " OR api IS NULL OR model IS NULL OR NOT json_valid(body) OR json_type(body) != 'array')"},
    {"tool calls and effects disagree",
     "SELECT count(*) FROM pic_entry e WHERE e.kind='assistant' AND e.seq IN (SELECT entry_seq FROM pic_effect)"
     " AND (SELECT count(*) FROM pic_effect f WHERE f.entry_seq=e.seq) !="
     " (SELECT count(*) FROM json_each(e.body) WHERE json_extract(value,'$.type')='toolCall')"},
    {"generation left started", "SELECT count(*) FROM pic_generation WHERE state='started'"},
    /* A branch summary with nothing that fit its budget made no request. */
    {"reply or compaction entry without exactly one done generation, or branch summary with more",
     "SELECT count(*) FROM pic_entry e WHERE e.kind IN ('assistant','answer','compaction','branch_summary') AND"
     " (SELECT count(*) FROM pic_generation g WHERE g.entry_seq=e.seq AND g.state='done' AND g.submission_id=e.submission_id)"
     " NOT IN (1, iif(e.kind = 'branch_summary', 0, 1))"},
    {"done generation without its entry",
     "SELECT count(*) FROM pic_generation g WHERE g.state='done' AND NOT EXISTS"
     " (SELECT 1 FROM pic_entry e WHERE e.seq=g.entry_seq AND e.kind IN ('assistant','answer','compaction','branch_summary'))"},
    {"too many attempts for a turn",
     "SELECT count(*) FROM pic_generation WHERE attempt < 1 OR attempt > " STR(PIC_GENERATION_ATTEMPTS)},
    {"stopped submission without its reason, or another with one, or with unfinished effects",
     "SELECT count(*) FROM pic_submission s WHERE (s.status='stopped') != (s.stop_reason IS NOT NULL) OR (s.status='stopped' AND EXISTS"
     " (SELECT 1 FROM pic_effect f JOIN pic_entry a ON a.seq=f.entry_seq WHERE a.submission_id=s.id AND f.state='intent'))"},
    {"failed submission without its error, or with unfinished effects",
     "SELECT count(*) FROM pic_submission s WHERE s.status='failed' AND (s.error IS NULL OR EXISTS"
     " (SELECT 1 FROM pic_effect f JOIN pic_entry a ON a.seq=f.entry_seq WHERE a.submission_id=s.id AND f.state='intent'))"},
    /* Calls of one turn may finish in any order; their results follow in call
     * order, so a settled call waits for its entry while an earlier one runs. */
    {"terminal effect without exactly one result",
     "SELECT count(*) FROM pic_effect f WHERE f.state IN ('done','unknown','skipped') AND (SELECT count(*) FROM pic_entry e"
     " WHERE e.kind='tool_result' AND e.effect_id=f.id) NOT IN (1, iif(EXISTS (SELECT 1 FROM pic_effect g WHERE"
     " g.entry_seq=f.entry_seq AND g.ordinal<f.ordinal AND g.state IN ('intent','started')), 0, 1))"},
    {"tool result while an earlier call of its turn has none",
     "SELECT count(*) FROM pic_entry r JOIN pic_effect f ON f.id=r.effect_id JOIN pic_effect g ON g.entry_seq=f.entry_seq"
     " AND g.ordinal<f.ordinal WHERE r.kind='tool_result' AND NOT EXISTS (SELECT 1 FROM pic_entry x WHERE"
     " x.kind='tool_result' AND x.effect_id=g.id)"},
    {"result for a non-terminal effect",
     "SELECT count(*) FROM pic_entry e WHERE e.kind='tool_result' AND NOT EXISTS (SELECT 1 FROM pic_effect f WHERE f.id=e.effect_id AND f.state IN ('done','unknown','skipped'))"},
    {"answer count disagrees with status",
     "SELECT count(*) FROM pic_submission s WHERE (SELECT count(*) FROM pic_entry e WHERE e.submission_id=s.id AND e.kind='answer') != (s.status='answered')"
     " AND NOT EXISTS (SELECT 1 FROM pic_bash b JOIN pic_entry x ON x.seq=b.entry_seq WHERE x.submission_id=s.id)"},
    {"bash message that is not the only user entry of an answered request",
     "SELECT count(*) FROM pic_bash b WHERE NOT EXISTS (SELECT 1 FROM pic_entry e JOIN pic_submission u ON u.id=e.submission_id"
     " WHERE e.seq=b.entry_seq AND e.kind='user' AND u.status='answered'"
     " AND (SELECT count(*) FROM pic_entry x WHERE x.submission_id=u.id AND x.from_seq IS NULL)=1)"},
    {"tool result in the wrong submission or before its call",
     "SELECT count(*) FROM pic_entry r JOIN pic_effect f ON f.id=r.effect_id JOIN pic_entry a ON a.seq=f.entry_seq"
     " WHERE r.kind='tool_result' AND (r.submission_id != a.submission_id OR r.seq < a.seq)"},
    {"a later assistant turn while earlier tool calls are unfinished",
     "SELECT count(*) FROM pic_effect f JOIN pic_entry a ON a.seq=f.entry_seq JOIN pic_entry b"
     " ON b.submission_id=a.submission_id AND b.seq > a.seq AND b.kind IN ('assistant','answer')"
     " WHERE f.state IN ('intent','started')"},
    {"tool results out of call order",
     "SELECT count(*) FROM pic_entry r1 JOIN pic_effect f1 ON f1.id=r1.effect_id JOIN pic_entry r2 ON r2.kind='tool_result'"
     " JOIN pic_effect f2 ON f2.id=r2.effect_id WHERE r1.kind='tool_result' AND f1.entry_seq=f2.entry_seq"
     " AND f1.ordinal < f2.ordinal AND r1.seq > r2.seq"},
    {"attachment without its image",
     "SELECT count(*) FROM pic_attachment a WHERE NOT EXISTS (SELECT 1 FROM pic_image i WHERE i.hash=a.image)"},
    {"attachment on something other than a user entry, tool result or queued message",
     "SELECT count(*) FROM pic_attachment a WHERE CASE WHEN a.entry_seq IS NOT NULL THEN NOT EXISTS"
     " (SELECT 1 FROM pic_entry e WHERE e.seq=a.entry_seq AND e.kind IN ('user','tool_result'))"
     " ELSE NOT EXISTS (SELECT 1 FROM pic_queued q WHERE q.id=a.queued_id) END"},
    {"attachment ordinals not 0..n-1",
     "SELECT count(*) FROM (SELECT 1 FROM pic_attachment GROUP BY entry_seq, queued_id"
     " HAVING min(ordinal) != 0 OR max(ordinal) != count(*) - 1)"},
    {"delivered message without its images",
     "SELECT count(*) FROM pic_queued q WHERE q.state='delivered' AND"
     " (SELECT group_concat(image) FROM (SELECT image FROM pic_attachment WHERE queued_id=q.id ORDER BY ordinal)) IS NOT"
     " (SELECT group_concat(image) FROM (SELECT image FROM pic_attachment WHERE entry_seq=q.entry_seq ORDER BY ordinal))"},
    {"image stored larger than its content",
     "SELECT count(*) FROM pic_image WHERE sz < 0 OR (data IS NOT NULL AND (length(data) > sz OR typeof(data) != 'blob'))"},
    {"image not of an inline type, or without its size",
     "SELECT count(*) FROM pic_image WHERE mime NOT IN ('image/png','image/jpeg','image/gif','image/webp')"
     " OR NOT ((width > 0 AND height > 0) OR (data IS NULL AND width = 0 AND height = 0))"},
    {"hook entry without the hook run it came from",
     "SELECT count(*) FROM pic_entry e WHERE e.kind='hook' AND NOT EXISTS (SELECT 1 FROM pic_hook_run r WHERE r.entry_seq=e.seq)"},
    {"hook run left started", "SELECT count(*) FROM pic_hook_run WHERE state='started'"},
    {"hook run naming a missing hook entry",
     "SELECT count(*) FROM pic_hook_run r WHERE r.entry_seq IS NOT NULL AND NOT EXISTS"
     " (SELECT 1 FROM pic_entry e WHERE e.seq=r.entry_seq AND e.kind='hook')"},
    {"entry after answer",
     "SELECT count(*) FROM pic_entry a JOIN pic_entry b ON a.submission_id=b.submission_id WHERE a.kind='answer' AND b.seq > a.seq"
     " AND b.from_seq IS NULL"},
};

int pic_check(pic_store *s) {
    for (size_t i = 0; i < sizeof invariants / sizeof invariants[0]; i++) {
        sqlite3_stmt *q = NULL;
        sqlite3_int64 bad = 0;
        if (sqlite3_prepare_v2(s->db, invariants[i].sql, -1, &q, NULL) != SQLITE_OK) {
            return fail(s, "check %s: %s", invariants[i].name, sqlite3_errmsg(s->db));
        }
        if (sqlite3_step(q) == SQLITE_ROW) {
            bad = sqlite3_column_int64(q, 0);
        }
        sqlite3_finalize(q);
        if (bad != 0) {
            return fail(s, "integrity violation: %s", invariants[i].name);
        }
    }
    return 0;
}

int pic_check_deep(pic_store *s) {
    sqlite3_stmt *q = NULL;
    sqlite3_int64 bad = 0;
    if (pic_check(s) != 0) {
        return -1;
    }
    if (sqlite3_prepare_v2(s->db,
                           "SELECT count(*) FROM pic_image WHERE data IS NOT NULL AND hash IS NOT pic_sha3(sqlar_uncompress(data, sz))",
                           -1, &q, NULL) != SQLITE_OK) {
        return fail(s, "check images: %s", sqlite3_errmsg(s->db));
    }
    if (sqlite3_step(q) == SQLITE_ROW) {
        bad = sqlite3_column_int64(q, 0);
    } else {
        bad = -1;
    }
    sqlite3_finalize(q);
    return bad == 0 ? 0 : bad < 0 ? fail(s, "check images: %s", sqlite3_errmsg(s->db))
                                  : fail(s, "integrity violation: image content does not match its hash");
}

/* pic_sha3(blob): its SHA3-256, hex, as images are named. */
static void sha3_fn(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    const unsigned char *in = sqlite3_value_blob(argv[0]);
    size_t n = (size_t)sqlite3_value_bytes(argv[0]);
    fsl_sha3_cx cx;
    (void)argc;
    if (sqlite3_value_type(argv[0]) == SQLITE_NULL) {
        sqlite3_result_null(ctx);
        return;
    }
    fsl_sha3_init2(&cx, FSL_SHA3_256);
    for (size_t at = 0; at < n; at += 1u << 30) {
        fsl_sha3_update(&cx, in + at, (unsigned)(n - at < (1u << 30) ? n - at : 1u << 30));
    }
    fsl_sha3_end(&cx);
    sqlite3_result_text(ctx, (const char *)cx.hex, -1, SQLITE_TRANSIENT);
}

#ifdef PIC_FAULTS
/* PIC_CRASH_AT=point:n exits abruptly on the nth arrival at point. */
void pic_fault(const char *point) {
    static int arrivals;
    const char *spec = getenv("PIC_CRASH_AT");
    const char *colon;
    size_t len;
    if (!spec || !(colon = strchr(spec, ':'))) {
        return;
    }
    len = (size_t)(colon - spec);
    if (strlen(point) != len || strncmp(spec, point, len) != 0) {
        return;
    }
    if (++arrivals == atoi(colon + 1)) {
        fprintf(stderr, "pic: injected crash at %s:%d\n", point, arrivals);
        _exit(77);
    }
}
#endif
