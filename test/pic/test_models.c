/* Model registry tests: built-in providers, provider/model resolution, Pi's
 * compat detection, and a user models file (via PIC_MODELS_FILE). */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "models.h"

static pic_model resolve(const char *name) {
    pic_model m;
    char err[256];
    if (pic_model_resolve(name, &m, err, sizeof err) != 0) {
        fprintf(stderr, "resolve %s: %s\n", name, err);
        assert(0);
    }
    return m;
}

static void refused(const char *name, const char *want) {
    pic_model m;
    char err[256] = "";
    assert(pic_model_resolve(name, &m, err, sizeof err) != 0);
    if (!strstr(err, want)) {
        fprintf(stderr, "resolve %s: error [%s] lacks [%s]\n", name, err, want);
        assert(0);
    }
}

static void write_file(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    assert(f && fputs(text, f) >= 0 && fclose(f) == 0);
}

int main(void) {
    char path[512], url[512];
    pic_model m;
    const char *tmp = getenv("TMPDIR");
    (void)snprintf(path, sizeof path, "%s/pic-models-test.json", tmp && *tmp ? tmp : "/tmp");
    setenv("PIC_MODELS_FILE", "/nonexistent/models.json", 1); /* no user file */

    /* Built-ins and naming. */
    m = resolve("anthropic/claude-opus-5-5");
    assert(m.api == PIC_API_ANTHROPIC && m.context_window == 1000000 && m.reasoning);
    assert(strcmp(m.key_env, "ANTHROPIC_API_KEY") == 0);
    pic_model_url(&m, url, sizeof url);
    assert(strcmp(url, "https://api.anthropic.com/v1/messages") == 0);
    m = resolve("claude-haiku-4-5"); /* a bare Claude id means Anthropic */
    assert(strcmp(m.provider, "anthropic") == 0 && m.context_window == 200000);
    m = resolve("openai/gpt-5.1-codex");
    assert(m.api == PIC_API_RESPONSES && strcmp(m.key_env, "OPENAI_API_KEY") == 0);
    assert(m.context_window == 128000 && m.max_tokens == 16384); /* Pi's defaults */
    pic_model_url(&m, url, sizeof url);
    assert(strcmp(url, "https://api.openai.com/v1/responses") == 0);
    m = resolve("openrouter/qwen/qwen3-coder"); /* model ids keep their own slashes */
    assert(m.api == PIC_API_CHAT && strcmp(m.id, "qwen/qwen3-coder") == 0);
    pic_model_url(&m, url, sizeof url);
    assert(strcmp(url, "https://openrouter.ai/api/v1/chat/completions") == 0);

    /* Pi's compat detection. */
    assert(strcmp(m.compat.thinking_format, "openrouter") == 0 && !m.compat.supports_developer_role);
    assert(!m.compat.anthropic_cache_control);
    m = resolve("openrouter/anthropic/claude-opus-5-5");
    assert(m.compat.anthropic_cache_control && m.compat.supports_developer_role);
    m = resolve("deepseek/deepseek-reasoner");
    assert(m.compat.requires_reasoning_content && m.compat.max_tokens_field_legacy && !m.compat.supports_store);
    assert(strcmp(m.compat.thinking_format, "deepseek") == 0);
    m = resolve("groq/llama-4");
    assert(m.compat.supports_store && !m.compat.max_tokens_field_legacy);

    refused("gpt-5", "provider/model");
    refused("nobody/model", "provider/model");
    refused("openai/", "no model");

    /* A user file: a local server, a model override and a provider override. */
    write_file(path,
               "{\"providers\":{"
               "\"local\":{\"baseUrl\":\"http://127.0.0.1:11434/v1/\",\"api\":\"openai-completions\","
               "\"apiKey\":\"$LOCAL_KEY\",\"headers\":{\"X-Team\":\"pic\"},\"compat\":{\"maxTokensField\":\"max_tokens\"},"
               "\"models\":[{\"id\":\"qwen3:32b\",\"reasoning\":true,\"contextWindow\":40960,\"maxTokens\":8192,"
               "\"compat\":{\"supportsStore\":false}}]},"
               "\"openai\":{\"baseUrl\":\"https://proxy.example/v1\","
               "\"modelOverrides\":{\"gpt-5\":{\"contextWindow\":400000}}},"
               "\"bad\":{\"baseUrl\":\"http://x\",\"api\":\"google-generative-ai\"},"
               "\"cmd\":{\"baseUrl\":\"http://x\",\"api\":\"openai-completions\",\"apiKey\":\"!pass show key\"}"
               "}}");
    setenv("PIC_MODELS_FILE", path, 1);
    m = resolve("local/qwen3:32b");
    assert(m.api == PIC_API_CHAT && strcmp(m.base_url, "http://127.0.0.1:11434/v1") == 0);
    assert(strcmp(m.key_env, "LOCAL_KEY") == 0 && m.key_literal[0] == '\0');
    assert(m.reasoning && m.context_window == 40960 && m.max_tokens == 8192);
    assert(m.compat.max_tokens_field_legacy && !m.compat.supports_store);
    assert(strcmp(m.headers, "X-Team: pic") == 0);
    m = resolve("local/other"); /* unknown id on a user provider: provider defaults */
    assert(m.context_window == 128000 && m.compat.supports_store);
    m = resolve("openai/gpt-5");
    assert(strcmp(m.base_url, "https://proxy.example/v1") == 0 && m.context_window == 400000);
    assert(m.api == PIC_API_RESPONSES && strcmp(m.key_env, "OPENAI_API_KEY") == 0);
    refused("bad/x", "not supported");
    refused("cmd/x", "not supported");
    write_file(path, "{not json");
    refused("local/x", "not valid JSON");
    remove(path);
    puts("models: all cases pass");
    return 0;
}
