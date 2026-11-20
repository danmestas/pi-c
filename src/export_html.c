/* A conversation as one self-contained HTML page (Pi's /export): inline
 * style, no scripts, no external resources. */
#include <stdio.h>
#include <string.h>

#include "pic.h"

static void esc(FILE *out, const char *s) {
    for (; s && *s; s++) {
        switch (*s) {
        case '&': fputs("&amp;", out); break;
        case '<': fputs("&lt;", out); break;
        case '>': fputs("&gt;", out); break;
        case '"': fputs("&quot;", out); break;
        default: fputc(*s, out); break;
        }
    }
}

/* Entry SEQ's images inline, as data URIs (Pi's message-image and tool-image). */
static void images(pic_store *s, sqlite3_int64 seq, const char *class, FILE *out) {
    sqlite3_stmt *q = NULL;
    if (sqlite3_prepare_v2(s->db,
                           "SELECT i.mime, pic_base64(sqlar_uncompress(i.data, i.sz)) FROM pic_attachment r"
                           " JOIN pic_image i ON i.hash = r.image WHERE r.entry_seq = ?1 ORDER BY r.ordinal",
                           -1, &q, NULL) != SQLITE_OK) {
        return;
    }
    sqlite3_bind_int64(q, 1, seq);
    while (sqlite3_step(q) == SQLITE_ROW) {
        if (sqlite3_column_type(q, 1) == SQLITE_NULL) { /* pruned */
            fputs("<div class=\"meta\">" PIC_IMAGE_REMOVED "</div>", out);
            continue;
        }
        fputs("<img src=\"data:", out);
        esc(out, (const char *)sqlite3_column_text(q, 0));
        fputs(";base64,", out);
        fputs((const char *)sqlite3_column_text(q, 1), out);
        fprintf(out, "\" class=\"%s\" alt=\"\">", class);
    }
    sqlite3_finalize(q);
}

static const char page_head[] =
    "<!doctype html>\n<html lang=\"en\"><head><meta charset=\"utf-8\">\n"
    "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n<title>";
static const char page_style[] =
    "</title>\n<style>\n"
    ":root{color-scheme:light dark;--bg:#fff;--fg:#1c1c1c;--dim:#6b6b6b;--user:#e8f0fe;--tool:#f3f3f3;--err:#b00020}\n"
    "@media(prefers-color-scheme:dark){:root{--bg:#161616;--fg:#e6e6e6;--dim:#9a9a9a;--user:#1f2a3d;--tool:#222;--err:#ff6b6b}}\n"
    "body{background:var(--bg);color:var(--fg);font:15px/1.5 ui-monospace,Menlo,Consolas,monospace;margin:0 auto;"
    "max-width:60rem;padding:1rem}\n"
    "h1{font-size:1.2rem}.meta{color:var(--dim)}\n"
    ".m{margin:.8rem 0;padding:.6rem .9rem;border-radius:6px;white-space:pre-wrap;overflow-wrap:anywhere}\n"
    ".user{background:var(--user)}.tool{background:var(--tool);color:var(--dim)}.err{color:var(--err)}\n"
    ".role{font-weight:bold;display:block;margin-bottom:.2rem}\n"
    ".message-image,.tool-image{display:block;max-width:100%;margin-top:.4rem;border-radius:4px}\n"
    "</style></head><body>\n";

int pic_export_html(pic_store *s, const char *session, FILE *out) {
    char id[64], name[256] = "";
    sqlite3_stmt *q = NULL;
    if (pic_session_resolve(s, session, id, sizeof id) != 0) {
        return -1;
    }
    if (sqlite3_prepare_v2(s->db, "SELECT coalesce(name, '') FROM pic_session WHERE id = ?1", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, id, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            (void)snprintf(name, sizeof name, "%s", (const char *)sqlite3_column_text(q, 0));
        }
    }
    sqlite3_finalize(q);
    fputs(page_head, out);
    esc(out, name[0] ? name : id);
    fputs(page_style, out);
    fputs("<h1>", out);
    esc(out, name[0] ? name : "pic conversation");
    fputs("</h1>\n<div class=\"meta\">conversation ", out);
    esc(out, id);
    fputs("</div>\n", out);
    /* The conversation's path, entry by entry; an assistant entry's text
     * parts, then its tool calls as "name(arguments)". */
    if (sqlite3_prepare_v2(
            s->db,
            "WITH RECURSIVE p(seq) AS (SELECT head_seq FROM pic_session WHERE id = ?1"
            " UNION ALL SELECT x.parent_seq FROM pic_entry x JOIN p ON x.seq = p.seq WHERE x.parent_seq IS NOT NULL)"
            " SELECT e.kind,"
            "  CASE WHEN e.kind IN ('assistant','answer') THEN coalesce((SELECT group_concat(json_extract(value,'$.text'),"
            "    char(10)) FROM json_each(e.body) WHERE json_extract(value,'$.type') = 'text'), '') ELSE e.body END,"
            "  CASE WHEN e.kind IN ('assistant','answer') THEN (SELECT group_concat(json_extract(value,'$.name') || '('"
            "    || json_extract(value,'$.arguments') || ')', char(10)) FROM json_each(e.body)"
            "    WHERE json_extract(value,'$.type') = 'toolCall') END,"
            "  f.tool, coalesce(f.is_error, 0), e.model, e.seq"
            " FROM pic_entry e JOIN p ON p.seq = e.seq LEFT JOIN pic_effect f ON f.id = e.effect_id ORDER BY e.seq",
            -1, &q, NULL) != SQLITE_OK) {
        (void)snprintf(s->err, sizeof s->err, "sql: %s", sqlite3_errmsg(s->db));
        return -1;
    }
    sqlite3_bind_text(q, 1, id, -1, SQLITE_STATIC);
    while (sqlite3_step(q) == SQLITE_ROW) {
        const char *kind = (const char *)sqlite3_column_text(q, 0), *text = (const char *)sqlite3_column_text(q, 1),
                   *calls = (const char *)sqlite3_column_text(q, 2), *tool = (const char *)sqlite3_column_text(q, 3),
                   *model = (const char *)sqlite3_column_text(q, 5);
        int is_error = sqlite3_column_int(q, 4);
        if (strcmp(kind, "user") == 0) {
            fputs("<div class=\"m user\"><span class=\"role\">user</span>", out);
        } else if (strcmp(kind, "tool_result") == 0) {
            fprintf(out, "<div class=\"m tool%s\"><span class=\"role\">", is_error ? " err" : "");
            esc(out, tool ? tool : "tool");
            fputs(" result</span>", out);
        } else if (strcmp(kind, "compaction") == 0) {
            fputs("<div class=\"m tool\"><span class=\"role\">compacted history</span>", out);
        } else if (strcmp(kind, "branch_summary") == 0) {
            fputs("<div class=\"m tool\"><span class=\"role\">branch summary</span>", out);
        } else if (strcmp(kind, "instructions") == 0 || strcmp(kind, "hook") == 0) {
            continue;
        } else {
            fputs("<div class=\"m\"><span class=\"role\">assistant", out);
            if (model && *model) {
                fputs(" <span class=\"meta\">", out);
                esc(out, model);
                fputs("</span>", out);
            }
            fputs("</span>", out);
        }
        esc(out, text);
        if (calls && *calls) {
            fputs(text && *text ? "\n" : "", out);
            fputs("<span class=\"meta\">", out);
            esc(out, calls);
            fputs("</span>", out);
        }
        images(s, sqlite3_column_int64(q, 6), strcmp(kind, "tool_result") == 0 ? "tool-image" : "message-image", out);
        fputs("</div>\n", out);
    }
    sqlite3_finalize(q);
    fputs("</body></html>\n", out);
    if (ferror(out)) {
        (void)snprintf(s->err, sizeof s->err, "cannot write the page");
        return -1;
    }
    return 0;
}
