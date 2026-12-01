/* Subscription sign-in: the OAuth machinery the provider flows share
 * (PKCE, the loopback callback, the device-code poll, token requests, the
 * browser) and the table of flows the composition root registers with the
 * credential store (cred.h). A flow lives in its own file (oauth_*.c) and
 * names its provider's endpoints; this file names none. No token is ever
 * printed, logged or put in an error. */
#ifndef PIC_OAUTH_H
#define PIC_OAUTH_H

#include <stddef.h>
#include <stdio.h>

#include "cred.h"

/* The terminal a sign-in talks to: messages to out, a pasted line from the
 * descriptor in. */
typedef struct {
    FILE *out;
    int in;
    int flags; /* PIC_CRED_NO_BROWSER */
    int json;  /* out takes JSON lines (the terminal interface reads them) */
} pic_oauth_io;

typedef struct {
    const char *provider;
    const char *label; /* "Sign in with ..." */
    /* As pic_cred_oauth_ops.login, on IO. */
    int (*login)(const pic_oauth_io *io, const char **kind, char **secret, char *err, size_t errcap);
    /* As pic_cred_oauth_ops.refresh. */
    int (*refresh)(const char *cred, char **out, char *err, size_t errcap);
    /* As pic_cred_oauth_ops.origin; NULL for a flow that hands back a key. */
    const char *(*origin)(void);
} pic_oauth_flow;

/* The ops to register with pic_cred_oauth_register. */
const pic_cred_oauth_ops *pic_oauth_ops(void);

/* ---- what the flows share ------------------------------------------------- */

/* BYTES random bytes as base64url without padding into out (cap at least
 * 4 * BYTES / 3 + 2). 0, or -1 without entropy. */
int pic_oauth_random(char *out, size_t cap, size_t bytes);
/* An RFC 7636 S256 pair: a 43-character verifier and its challenge. 0 or -1. */
int pic_oauth_pkce(char verifier[64], char challenge[64]);
/* 1 when A and B are equal, in time that depends only on their lengths. */
int pic_oauth_same(const char *a, const char *b);
/* NAME's value in an application/x-www-form-urlencoded string, decoded
 * (malloc'd), or NULL when it is absent. */
char *pic_oauth_param(const char *query, const char *name);
/* A form body or query from NULL-terminated name, value pairs (malloc'd):
 * each value percent-encoded; a NULL value leaves its pair out. */
char *pic_oauth_form(const char *const *pairs);
/* POSTs FORM (urlencoded) to URL: 0 with the status and the body (malloc'd,
 * at most 1 MB) whatever the status; -1 with err on a transport failure. The
 * caller wipes the form, which holds codes and tokens. */
int pic_oauth_post(const char *url, const char *form, int json, int *status, char **body, char *err, size_t errcap);
/* POSTs BODY_IN with CONTENT_TYPE (NULL: application/x-www-form-urlencoded), Accept: application/json,
 * and optional EXTRA_HEADERS ("Name: value", NEXTRA entries), 15 s timeout: 0 with status and body
 * (malloc'd, at most 1 MB); -1 with err on transport failure. */
int pic_oauth_post_ex(const char *url, const char *body_in, const char *content_type, const char *const *extra_headers,
                      size_t nextra, int *status, char **body, char *err, size_t errcap);
/* GETs URL with Accept: application/json and optional EXTRA_HEADERS ("Name: value", NEXTRA entries),
 * 15 s timeout: 0 with status and body (malloc'd, at most 1 MB); -1 with err on transport failure. */
int pic_oauth_get(const char *url, const char *const *extra_headers, size_t nextra, int *status, char **body, char *err,
                  size_t errcap);
/* A token endpoint's error, as "error: description" from its JSON body
 * (never the body itself, which could echo what was sent), into err. */
void pic_oauth_error(int status, const char *body, char *err, size_t errcap);
/* PATH's string value in the JSON object JSON (malloc'd), or NULL. */
char *pic_oauth_json_text(const char *json, const char *path);
/* PATH's number in JSON, or -1 when it is not a positive number. */
double pic_oauth_json_number(const char *json, const char *path);

/* The loopback redirect: one listening socket on 127.0.0.1 or [::1] only. */
typedef struct {
    int fd, port;
    char path[256];
    const char *state;
} pic_oauth_callback;
/* Listens on 127.0.0.1:PORT (0: any free port) for GET PATH. 0; -2 with err
 * when the port is taken; -1 with err otherwise. */
int pic_oauth_listen(pic_oauth_callback *c, int port, const char *path, const char *state, char *err, size_t errcap);
/* Listens on loopback HOST ("::1" / "[::1]" for IPv6 loopback, else 127.0.0.1):PORT for GET PATH.
 * Rejects PATH >= sizeof(c->path). 0; -2 when taken; -1 otherwise. */
int pic_oauth_listen_host(pic_oauth_callback *c, const char *host, int port, const char *path, const char *state,
                          char *err, size_t errcap);
/* Waits up to TIMEOUT seconds for the browser's redirect to C, or for a
 * pasted line on IO's terminal, whichever comes first. A redirect is taken
 * once: to PATH, with C's state (compared in constant time), carrying code
 * or error; anything else is answered and waited past. A pasted line is
 * returned as it is in *pasted, for the flow to read (a redirect URL or a
 * bare code). 0 with *query (the redirect's query string) or *pasted
 * (malloc'd); -1 with err. C may be NULL: the pasted line alone. */
int pic_oauth_wait(pic_oauth_callback *c, const pic_oauth_io *io, int timeout, char **query, char **pasted, char *err,
                   size_t errcap);
void pic_oauth_close(pic_oauth_callback *c);
/* The query of a pasted redirect URL that starts with REDIRECT (scheme,
 * host, port and path), its state checked against STATE: 0 with *query
 * (malloc'd); -1 with err. */
int pic_oauth_pasted_query(const char *pasted, const char *redirect, const char *state, char **query, char *err,
                           size_t errcap);
/* Opens URL (http or https only) in the user's browser, unless IO says not
 * to; the URL is printed either way ({"type":"auth_url"} in JSON). */
void pic_oauth_show_url(const pic_oauth_io *io, const char *url, const char *instructions);
/* A progress line for the user ({"type":"progress"} in JSON). */
void pic_oauth_say(const pic_oauth_io *io, const char *message);

/* RFC 8628's device authorization grant: asks DEVICE_URL for a code (FORM
 * is the request: client_id and scope), shows the user where to enter it,
 * and polls TOKEN_URL (with client_id) until the grant: 0 with the token
 * response's JSON (malloc'd); -1 with err when it is denied, expires or
 * fails. */
int pic_oauth_device(const pic_oauth_io *io, const char *device_url, const char *token_url, const char *form,
                     const char *client_id, char **token, char *err, size_t errcap);

/* Test seams (dev builds only): ENV's value, or FALLBACK. */
const char *pic_oauth_seam(const char *env, const char *fallback);

extern const pic_oauth_flow pic_oauth_flow_openai;
extern const pic_oauth_flow pic_oauth_flow_openrouter;

#endif
