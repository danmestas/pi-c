/* The conversation tree (Pi's /tree): the requests of every branch that
 * shares a root with SESSION, one JSON line each, in tree order. Forks share
 * entries, so a branch point is a request with several follow-ups. */
#include <stdio.h>

#include "pic.h"

#define PIC_TREE_CTE                                                                                                       \
    "WITH RECURSIVE cur(seq) AS (SELECT head_seq FROM pic_session WHERE id = ?1"                                           \
    "  UNION ALL SELECT e.parent_seq FROM pic_entry e JOIN cur ON e.seq = cur.seq WHERE e.parent_seq IS NOT NULL),"         \
    " turn(seq, parent, path, indent) AS ("                                                                                \
    "  SELECT seq, NULL, printf('%09d', seq), 0 FROM pic_entry WHERE kind = 'user' AND seq = (SELECT min(seq) FROM cur)"  \
    "  UNION ALL"                                                                                                          \
    "  SELECT c.seq, t.seq, t.path || printf('%09d', c.seq),"                                                              \
    "   t.indent + ((SELECT count(*) FROM pic_entry k WHERE k.kind = 'user' AND k.parent_seq IN"                          \
    "     (SELECT seq FROM pic_entry WHERE submission_id = (SELECT submission_id FROM pic_entry WHERE seq = t.seq))"      \
    "     AND k.submission_id != (SELECT submission_id FROM pic_entry WHERE seq = t.seq)) > 1)"                            \
    "  FROM turn t JOIN pic_entry c ON c.kind = 'user' AND c.parent_seq IN"                                               \
    "   (SELECT seq FROM pic_entry WHERE submission_id = (SELECT submission_id FROM pic_entry WHERE seq = t.seq))"        \
    "   AND c.submission_id != (SELECT submission_id FROM pic_entry WHERE seq = t.seq)) "

static int tree_query(pic_store *s, const char *session, const char *sql, FILE *out) {
    sqlite3_stmt *q = NULL;
    char id[64];
    if (pic_session_resolve(s, session, id, sizeof id) != 0) {
        return -1;
    }
    if (sqlite3_prepare_v2(s->db, sql, -1, &q, NULL) != SQLITE_OK) {
        (void)snprintf(s->err, sizeof s->err, "sql: %s", sqlite3_errmsg(s->db));
        return -1;
    }
    sqlite3_bind_text(q, 1, id, -1, SQLITE_STATIC);
    while (sqlite3_step(q) == SQLITE_ROW) {
        fprintf(out, "%s\n", (const char *)sqlite3_column_text(q, 0));
    }
    sqlite3_finalize(q);
    return 0;
}

/* A request starts at its first user entry; steering delivered into it is
 * not a request of its own. seq: the request's user entry; end: its last entry (where a branch from it
 * continues; a branch summary made there belongs to the request but is not its end); parent: the request before it; indent: how many branch points
 * lie above; active: on SESSION's path; sessions: ids whose head is in it. */
int pic_tree_json(pic_store *s, const char *session, FILE *out) {
    return tree_query(
        s, session,
        PIC_TREE_CTE
        "SELECT json_object('seq', t.seq, 'parent', t.parent,"
        "  'end', (SELECT max(x.seq) FROM pic_entry x WHERE x.submission_id = e.submission_id AND x.kind != 'branch_summary'),"
        "  'indent', t.indent, 'active', json(iif(t.seq IN (SELECT seq FROM cur), 'true', 'false')),"
        "  'text', e.body,"
        "  'sessions', (SELECT group_concat(s2.id, ',') FROM pic_session s2 WHERE s2.head_seq IN"
        "    (SELECT seq FROM pic_entry WHERE submission_id = e.submission_id)))"
        " FROM turn t JOIN pic_entry e ON e.seq = t.seq ORDER BY t.path",
        out);
}

int pic_tree_all_json(pic_store *s, const char *session, FILE *out) {
    return tree_query(
        s, session,
        PIC_TREE_CTE
        "SELECT json_object('seq', e.seq, 'parent', t.parent,"
        "  'end', coalesce((SELECT max(x.seq) FROM pic_entry x WHERE x.submission_id = e.submission_id AND x.kind != 'branch_summary'), e.seq),"
        "  'indent', t.indent + (e.kind != 'user'), 'active', json(iif(e.seq IN (SELECT seq FROM cur), 'true', 'false')),"
        "  'kind', e.kind,"
        "  'bash', json(iif(EXISTS(SELECT 1 FROM pic_bash b WHERE b.entry_seq = e.seq), 'true', 'false')),"
        "  'text', CASE"
        "   WHEN e.kind = 'user' THEN coalesce((SELECT '$ ' || b.command FROM pic_bash b WHERE b.entry_seq = e.seq), e.body)"
        "   WHEN e.kind IN ('assistant', 'answer') THEN CASE WHEN json_valid(e.body) THEN coalesce("
        "    (SELECT group_concat(json_extract(j.value, '$.text'), ' ') FROM json_each(e.body) j"
        "     WHERE json_extract(j.value, '$.type') = 'text' AND json_extract(j.value, '$.text') != ''),"
        "    (SELECT group_concat('[tool: ' || json_extract(j.value, '$.name') || ']', ' ') FROM json_each(e.body) j"
        "     WHERE json_extract(j.value, '$.type') = 'toolCall'),"
        "    '[thinking]') ELSE e.body END"
        "   WHEN e.kind = 'tool_result' THEN '[tool result: ' || coalesce((SELECT f.tool FROM pic_effect f WHERE f.id = e.effect_id), 'tool') || '] ' || e.body"
        "   WHEN e.kind = 'compaction' THEN '[compaction] ' || e.body"
        "   WHEN e.kind = 'branch_summary' THEN '[branch summary] ' || e.body"
        "   ELSE e.body END,"
        "  'sessions', (SELECT group_concat(s2.id, ',') FROM pic_session s2 WHERE s2.head_seq IN"
        "    (SELECT seq FROM pic_entry WHERE submission_id = e.submission_id)))"
        " FROM turn t JOIN pic_entry u ON u.seq = t.seq"
        " JOIN pic_entry e ON e.submission_id = u.submission_id AND e.kind != 'branch_summary'"
        " ORDER BY t.path, e.seq",
        out);
}
