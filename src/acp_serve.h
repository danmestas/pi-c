/* pic acp (acp_serve.c): ACP v1 JSON-RPC 2.0 server over stdio, exposing pic's durable
 * conversations, tools, permission gates, mid-task cancellation, and session forking to any ACP
 * client (locally over stdio or over HTTP+SSE through tools/pic-acp-sidecar.py). */
#ifndef PIC_ACP_SERVE_H
#define PIC_ACP_SERVE_H

#include <stddef.h>

#include "pic.h"

typedef struct {
    const char *workspace;            /* default workspace directory */
    const char *db_path;              /* default journal path */
    int db_explicit;                  /* nonzero when --db was passed explicitly */
    const char *model;                /* default model ("provider/id") */
    const char *thinking;             /* default thinking level, or NULL */
    const char *permission_mode;      /* default permission mode, or NULL ("allow") */
    const char *provider_script;      /* optional --provider-script file */
    const char *provider_url;         /* optional --provider-url endpoint */
    int exec_seconds;                 /* bash default timeout */
    long max_requests;                /* default per-request cap (0: none) */
    long context_window;              /* --context-window (-1: model default) */
    const char *system_replace;       /* CLI --system-prompt, or NULL */
    const char *const *system_append; /* CLI --append-system-prompt entries */
    size_t system_nappend;
    /* Composition-root callbacks so pic acp uses the same store hooks, policies, default journal
     * path, and provider wiring as the rest of pic. */
    int (*open_store)(pic_store *s, const char *db_path);
    int (*default_db)(const char *workspace, char *out, size_t cap);
    int (*make_provider)(pic_provider *p, const char *model, const char *thinking, const char *url,
                         const char *workspace, char *err, size_t errcap);
    int (*provider_for)(pic_store *s, pic_provider *p, const char *model, const char *thinking);
} pic_acp_serve_opts;

/* Runs the ACP v1 JSON-RPC 2.0 server on stdin/stdout until EOF. Returns 0 on clean EOF, 1 on
 * startup failure. */
int pic_acp_serve(const pic_acp_serve_opts *opts);

#endif
