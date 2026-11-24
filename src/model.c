/* The model seam (model.h): the registered source's answers, and Pi's
 * thinking-level rules over a resolved model. */
#include <stdio.h>
#include <string.h>

#include "cred.h"
#include "model.h"

const char *const pic_thinking_names[PIC_THINKING_LEVELS] = {"off", "minimal", "low", "medium", "high", "xhigh", "max"};

static const pic_model_source *registered;

void pic_model_source_register(const pic_model_source *s) { registered = s; }

int pic_model_resolve(const char *name, pic_model *out, char *err, size_t errcap) {
    if (!registered || !registered->resolve) {
        memset(out, 0, sizeof *out);
        (void)snprintf(err, errcap, "no model source: cannot resolve %s", name ? name : "(none)");
        return -1;
    }
    return registered->resolve(name, out, err, errcap);
}

char *pic_usage_priced(const pic_model *m, const char *raw_usage) {
    return registered && registered->priced && raw_usage ? registered->priced(m, raw_usage) : NULL;
}

int pic_model_usable(const char *model, const char *label, char *why, size_t cap) {
    pic_model m;
    char err[256];
    why[0] = '\0';
    if (pic_model_resolve(model, &m, err, sizeof err) != 0) {
        (void)snprintf(why, cap, "this conversation ran on %s, which pic no longer knows", model);
        return PIC_MODEL_UNKNOWN;
    }
    /* a server that needs no key (no variable, no literal) is always usable */
    if ((m.key_env[0] || m.key_literal[0]) && pic_cred_source_of(m.provider, m.key_env, m.key_literal) == PIC_CRED_NONE) {
        (void)snprintf(why, cap, "this conversation ran on %s, and %s has no key now", model, m.provider);
        return PIC_MODEL_NO_KEY;
    }
    if (label && *label && !pic_cred_has(m.provider, label, m.key_env, m.key_literal)) {
        (void)snprintf(why, cap, "this conversation ran on %s with the key \"%s\", which %s no longer has", model, label,
                       m.provider);
        return PIC_MODEL_KEY_GONE;
    }
    return PIC_MODEL_USABLE;
}

int pic_thinking_index(const char *level) {
    for (int i = 0; level && i < PIC_THINKING_LEVELS; i++) {
        if (strcmp(level, pic_thinking_names[i]) == 0) {
            return i;
        }
    }
    return -1;
}

int pic_model_thinking_map(const pic_model *m, const char *level, const char **value) {
    int i = pic_thinking_index(level);
    if (i < 0 || m->thinking_map.state[i] == 0) {
        return 0;
    }
    if (m->thinking_map.state[i] == 2 && value) {
        *value = m->thinking_map.value[i];
    }
    return m->thinking_map.state[i];
}

static int thinking_supported(const pic_model *m, int i) {
    int state = m->thinking_map.state[i];
    if (!m->reasoning) {
        return i == 0;
    }
    if (state == 1) {
        return 0;
    }
    return i < 5 || state != 0;
}

int pic_model_thinking_levels(const pic_model *m, const char *out[PIC_THINKING_LEVELS]) {
    int n = 0;
    for (int i = 0; i < PIC_THINKING_LEVELS; i++) {
        if (thinking_supported(m, i)) {
            out[n++] = pic_thinking_names[i];
        }
    }
    return n;
}

const char *pic_model_thinking_clamp(const pic_model *m, const char *level) {
    int want = pic_thinking_index(level), first = -1;
    for (int i = 0; i < PIC_THINKING_LEVELS; i++) {
        if (thinking_supported(m, i)) {
            first = first < 0 ? i : first;
            if (i == want) {
                return pic_thinking_names[i];
            }
        }
    }
    if (want < 0) {
        return pic_thinking_names[first < 0 ? 0 : first];
    }
    for (int i = want; i < PIC_THINKING_LEVELS; i++) {
        if (thinking_supported(m, i)) {
            return pic_thinking_names[i];
        }
    }
    for (int i = want - 1; i >= 0; i--) {
        if (thinking_supported(m, i)) {
            return pic_thinking_names[i];
        }
    }
    return pic_thinking_names[first < 0 ? 0 : first];
}

const char *pic_model_thinking_effort(const pic_model *m, const char *level) {
    const char *mapped = NULL;
    return pic_model_thinking_map(m, level, &mapped) == 2 ? mapped : level;
}
