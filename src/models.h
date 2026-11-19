/* Model registry: which provider, wire API, endpoint and credential a model
 * name means. Names are "provider/model" as in Pi; built-in providers carry
 * Pi's base URLs, APIs and key variables, and ~/.pic/models.json (or Pi's
 * ~/.pi/agent/models.json) adds or overrides providers and models. */
#ifndef PIC_MODELS_H
#define PIC_MODELS_H

#include <stddef.h>

typedef enum { PIC_API_ANTHROPIC, PIC_API_CHAT, PIC_API_RESPONSES } pic_api;

/* openai-completions dialect switches, named after Pi's compat flags. */
typedef struct {
    int supports_store;              /* send store:false */
    int supports_developer_role;     /* developer role for reasoning models */
    int supports_usage_in_streaming; /* stream_options.include_usage */
    int supports_reasoning_effort;   /* send reasoning_effort */
    int max_tokens_field_legacy;     /* max_tokens instead of max_completion_tokens */
    int requires_reasoning_content;  /* empty reasoning_content on replayed turns (DeepSeek) */
    int anthropic_cache_control;     /* OpenRouter anthropic/... models take cache_control */
    char thinking_format[24];        /* openai, openrouter, deepseek, zai, qwen, together */
} pic_compat;

typedef struct {
    char provider[64];
    char id[192];       /* the model id sent on the wire */
    pic_api api;
    char base_url[256]; /* without a trailing slash */
    char key_env[64];   /* variable holding the key; "" means no key */
    char key_literal[256]; /* a key written into models.json, if that is how it was given */
    char headers[1024]; /* extra "Name: value" lines, '\n' separated */
    int reasoning;
    long context_window, max_tokens;
    pic_compat compat;
} pic_model;

/* Resolves NAME ("provider/model", or a bare built-in model id) using the
 * built-in table and the user's models file. 0, or -1 with err. */
int pic_model_resolve(const char *name, pic_model *out, char *err, size_t errcap);
const char *pic_api_name(pic_api api);
/* The request URL for a model: base URL plus the API's path. */
void pic_model_url(const pic_model *m, char *out, size_t cap);
/* Whether PROVIDER has a key configured (its variable set, or a key in the
 * models file), or needs none: Pi shows only these in its model picker. */
int pic_model_available(const char *provider);
/* Calls fn for each model the models file defines (providers.*.models[]). */
int pic_models_each_user(int (*fn)(void *ctx, const char *provider, const char *json), void *ctx);

#endif
