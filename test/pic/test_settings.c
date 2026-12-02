/* The settings list (settings.c): every row's check against the values its
 * readers take, the defaults against the constants the code uses, field
 * writes as JSON of the type the readers expect, a bad stored value read as
 * the default, and the change counter. HOME must be a private directory. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "codemode.h"
#include "compact.h"
#include "model.h"
#include "pic.h"
#include "remote.h"
#include "settings.h"
#include "userdb.h"

static int ok(const pic_setting_def *d, const char *v) {
    char err[256];
    return pic_settings_check(d, v, err, sizeof err) == 0;
}

static const pic_setting_def *row(const char *id) {
    const pic_setting_def *d = pic_settings_find(id);
    if (!d) {
        fprintf(stderr, "no row %s\n", id);
        abort();
    }
    return d;
}

/* When each row applies, as the code that reads it does (see settings.h). */
static const struct {
    const char *id;
    pic_setting_applies applies;
} when[] = {
    {"defaultModel", PIC_APPLY_NEW_CONVERSATION},
    {"defaultThinkingLevel", PIC_APPLY_NEXT_REQUEST},
    {"rememberModel", PIC_APPLY_NOW},
    {"scopedModels", PIC_APPLY_NOW},
    {"defaultTools", PIC_APPLY_NEXT_REQUEST},
    {"thinkingBudgets.minimal", PIC_APPLY_NEXT_REQUEST},
    {"thinkingBudgets.low", PIC_APPLY_NEXT_REQUEST},
    {"thinkingBudgets.medium", PIC_APPLY_NEXT_REQUEST},
    {"thinkingBudgets.high", PIC_APPLY_NEXT_REQUEST},
    {"theme", PIC_APPLY_NOW},
    {"tuiMode", PIC_APPLY_NOW},
    {"hideThinking", PIC_APPLY_NOW},
    {"hyperlinks", PIC_APPLY_NOW},
    {"terminal.showTerminalProgress", PIC_APPLY_NOW},
    {"terminal.showImages", PIC_APPLY_NOW},
    {"fullscreenScrollbar", PIC_APPLY_NOW},
    {"fullscreenExitOutput", PIC_APPLY_EXIT},
    {"quietStartup", PIC_APPLY_NEXT_USE},
    {"mouse", PIC_APPLY_NOW},
    {"fullscreenCopyOnSelect", PIC_APPLY_NOW},
    {"fullscreenWheelScrollLines", PIC_APPLY_NOW},
    {"toolExecution", PIC_APPLY_NEXT_REQUEST},
    {"steeringMode", PIC_APPLY_NEXT_USE},
    {"followUpMode", PIC_APPLY_NEXT_USE},
    {"codemode", PIC_APPLY_NEW_CONVERSATION},
    {"codemode.mode", PIC_APPLY_NEW_CONVERSATION},
    {"codemode.inlineBudget", PIC_APPLY_NEW_CONVERSATION},
    {"enableSkillCommands", PIC_APPLY_NOW},
    {"treeFilterMode", PIC_APPLY_NOW},
    {"externalEditor", PIC_APPLY_NEXT_USE},
    {"shellPath", PIC_APPLY_NEXT_USE},
    {"shellCommandPrefix", PIC_APPLY_NEXT_USE},
    {"defaultProjectTrust", PIC_APPLY_NEXT_USE},
    {"doubleEscapeAction", PIC_APPLY_NOW},
    {"notifyWhenDone", PIC_APPLY_REPLY_END},
    {"cacheRetention", PIC_APPLY_NEXT_REQUEST},
    {"autoUpdate", PIC_APPLY_NEXT_USE},
    {"autoUpdate.source", PIC_APPLY_NEXT_USE},
    {"webSearch", PIC_APPLY_NEXT_REQUEST},
    {"sessionShareDestination", PIC_APPLY_NOW},
    {"artifactsUrl", PIC_APPLY_NOW},
    {"offline", PIC_APPLY_NOW},
    {"permissionMode", PIC_APPLY_NEW_CONVERSATION},
    {"readOnlyTools", PIC_APPLY_NEXT_REQUEST},
    {"branchSummary.skipPrompt", PIC_APPLY_NOW},
    {"subagents.enabled", PIC_APPLY_NEXT_REQUEST},
    {"subagents.defaultHarness", PIC_APPLY_NEXT_USE},
    {"subagents.maxDepth", PIC_APPLY_NEXT_USE},
    {"subagents.maxConcurrent", PIC_APPLY_NEXT_USE},
    {"subagents.maxSpend", PIC_APPLY_NEXT_USE},
    {"subagents.terseMode", PIC_APPLY_NEXT_USE},
    {"subagents.systemPrompt", PIC_APPLY_NEXT_USE},
    {"compaction.enabled", PIC_APPLY_NEXT_REQUEST},
    {"compaction.reserveTokens", PIC_APPLY_NEXT_REQUEST},
    {"compaction.keepRecentTokens", PIC_APPLY_NEXT_REQUEST},
    {"lapseCompaction", PIC_APPLY_NEXT_REQUEST},
    {"lapseMode", PIC_APPLY_NEXT_REQUEST},
    {"lapseSeconds", PIC_APPLY_NEXT_REQUEST},
    {"lapseFloorTokens", PIC_APPLY_NEXT_REQUEST},
    {"skillBudget", PIC_APPLY_NEXT_REQUEST},
    {"rewindMaxBytes", PIC_APPLY_NEXT_REQUEST},
    {"imageRetentionDays", PIC_APPLY_NEXT_USE},
    {"images.autoResize", PIC_APPLY_NEXT_USE},
    {"images.blockImages", PIC_APPLY_NEXT_USE},
    {"piSessionFiles", PIC_APPLY_NEXT_USE},
    {"remote.relay", PIC_APPLY_NEXT_USE},
    {"remote.invite", PIC_APPLY_NEXT_USE},
    {"remote.phonePairing", PIC_APPLY_NEXT_USE},
    {"remote.notify", PIC_APPLY_REPLY_END},
    {"remote.folders", PIC_APPLY_NEXT_USE},
    {"keyExpiryWarnDays", PIC_APPLY_NEXT_USE},
    {"passphraseCommand", PIC_APPLY_NEXT_USE},
};

static void every_row(void) {
    static const char *const groups[] = {"Model", "Display", "Mouse", "Behaviour", "Context", "Files", "Phones", "Sign-in"};
    size_t g = 0, n = pic_settings_count();
    char buf[64];
    assert(n == sizeof when / sizeof when[0]);
    for (size_t i = 0; i < n; i++) {
        const pic_setting_def *d = pic_settings_at(i);
        assert(strcmp(d->id, when[i].id) == 0 && d->applies == when[i].applies);
        assert(pic_settings_find(d->id) == d);
        /* groups come in order, each once */
        while (g < 8 && strcmp(d->group, groups[g]) != 0) {
            g++;
        }
        assert(g < 8);
        assert(*d->name && strlen(d->name) <= 26 && *d->description && strlen(d->description) <= 120);
        assert(!d->field || (strncmp(d->id, d->key, strlen(d->key)) == 0 && d->id[strlen(d->key)] == '.' &&
                             strcmp(d->id + strlen(d->key) + 1, d->field) == 0));
        if (d->field) {
            (void)snprintf(buf, sizeof buf, "$.%s", d->field);
            assert(pic_settings_find_path(d->key, buf) == d);
        }
        /* the default is allowed, or worked out (and then said how) */
        assert(*d->def ? ok(d, d->def) : d->def_label != NULL);
        assert(ok(d, NULL));
        switch (d->kind) {
        case PIC_SET_CHOICE:
            assert(d->values[0] && d->values[1]);
            for (size_t k = 0; k < PIC_SETTING_VALUES && d->values[k]; k++) {
                assert(ok(d, d->values[k]));
                (void)snprintf(buf, sizeof buf, "%s ", d->values[k]);
                assert(!ok(d, buf));
                assert(!d->labels[0] || d->labels[k]);
            }
            assert(!ok(d, "") && !ok(d, "bogus") && !ok(d, "TRUE"));
            break;
        case PIC_SET_NUMBER:
            (void)snprintf(buf, sizeof buf, "%lld", d->min);
            assert(ok(d, buf));
            (void)snprintf(buf, sizeof buf, "%lld", d->max);
            assert(ok(d, buf));
            (void)snprintf(buf, sizeof buf, "%lld", d->max + 1);
            assert(!ok(d, buf));
            (void)snprintf(buf, sizeof buf, "%lld", d->min - 1);
            assert(!ok(d, buf));
            assert(!ok(d, "") && !ok(d, "12a") && !ok(d, " 5") && !ok(d, "5 ") && !ok(d, "+5") && !ok(d, "0x10") &&
                   !ok(d, "99999999999999999999"));
            assert(d->unit && *d->unit);
            break;
        case PIC_SET_TEXT:
        case PIC_SET_PICKER:
            assert(!ok(d, "a\nb") && !ok(d, "a\tb\x1b"));
            break;
        }
    }
    assert(g == 7);
    assert(!pic_settings_find("lastModel") && !pic_settings_find("retry") && !pic_settings_find("lapseHoldout") &&
           !pic_settings_find("branchSummary.reserveTokens") && !pic_settings_find("compaction.modelOverrides"));
    printf("PASS: every row's check takes its values and refuses others (%zu rows)\n", n);
}

static void defaults_match_the_code(void) {
    char b[32];
    const pic_setting_def *t = row("defaultThinkingLevel");
    for (int i = 0; i < PIC_THINKING_LEVELS; i++) {
        assert(strcmp(t->values[i], pic_thinking_names[i]) == 0);
    }
    assert(!t->values[PIC_THINKING_LEVELS]);
    (void)snprintf(b, sizeof b, "%d", PIC_RESERVE_TOKENS);
    assert(strcmp(row("compaction.reserveTokens")->def, b) == 0);
    (void)snprintf(b, sizeof b, "%d", PIC_KEEP_RECENT_TOKENS);
    assert(strcmp(row("compaction.keepRecentTokens")->def, b) == 0);
    (void)snprintf(b, sizeof b, "%d", PIC_LAPSE_FLOOR);
    assert(strcmp(row("lapseFloorTokens")->def, b) == 0);
    (void)snprintf(b, sizeof b, "%lld", PIC_REWIND_MAX_BYTES);
    assert(strcmp(row("rewindMaxBytes")->def, b) == 0);
    (void)snprintf(b, sizeof b, "%d", PIC_CODEMODE_INLINE_BUDGET);
    assert(strcmp(row("codemode.inlineBudget")->def, b) == 0);
    assert(strcmp(row("codemode.mode")->def, "on") == 0);
    assert(strcmp(row("quietStartup")->def, "false") == 0);
    assert(strcmp(row("terminal.showTerminalProgress")->def, "false") == 0);
    assert(strcmp(row("steeringMode")->def, "one-at-a-time") == 0);
    assert(strcmp(row("followUpMode")->def, "one-at-a-time") == 0);
    assert(strcmp(row("enableSkillCommands")->def, "true") == 0);
    assert(strcmp(row("treeFilterMode")->def, "default") == 0);
    assert(strcmp(row("defaultProjectTrust")->def, "ask") == 0);
    assert(strcmp(row("thinkingBudgets.minimal")->def, "0") == 0);
    assert(strcmp(row("thinkingBudgets.low")->def, "0") == 0);
    assert(strcmp(row("thinkingBudgets.medium")->def, "0") == 0);
    assert(strcmp(row("thinkingBudgets.high")->def, "0") == 0);
    assert(strcmp(row("remote.relay")->def, PIC_REMOTE_RELAY) == 0);
    assert(row("lapseSeconds")->min == 1 && row("lapseFloorTokens")->min == 0 && row("skillBudget")->min == 0 &&
           row("codemode.inlineBudget")->min == 1 && row("thinkingBudgets.minimal")->min == 0);
    printf("PASS: the defaults are the code's constants\n");
}

static void text_checks(void) {
    assert(ok(row("defaultModel"), "fake/m") && !ok(row("defaultModel"), "m") && !ok(row("defaultModel"), "/m") &&
           !ok(row("defaultModel"), "a/") && !ok(row("defaultModel"), "a b/c"));
    assert(ok(row("defaultTools"), "read,bash") && ok(row("defaultTools"), "+grep,-write") &&
           ok(row("defaultTools"), "read") && ok(row("defaultTools"), "") && !ok(row("defaultTools"), "read,,bash") &&
           !ok(row("defaultTools"), "+") && !ok(row("defaultTools"), "re;ad"));
    assert(ok(row("remote.relay"), "https://relay.example") && ok(row("remote.relay"), "http://127.0.0.1:9") &&
           !ok(row("remote.relay"), "ftp://x") && !ok(row("remote.relay"), "https://") &&
           !ok(row("remote.relay"), "https://a b"));
    assert(ok(row("theme"), "light/dark") && !ok(row("theme"), ""));
    assert(ok(row("externalEditor"), "nvim --") && !ok(row("externalEditor"), "") && !ok(row("externalEditor"), "   "));
    assert(ok(row("shellPath"), "/bin/sh") && ok(row("shellPath"), "zsh") && !ok(row("shellPath"), "") &&
           !ok(row("shellPath"), " \t "));
    assert(ok(row("shellCommandPrefix"), "set -eu") && !ok(row("shellCommandPrefix"), "") &&
           !ok(row("shellCommandPrefix"), "   "));
    assert(ok(row("passphraseCommand"), "security find-generic-password -w -s pic"));
    assert(ok(row("subagents.maxSpend"), "0") && ok(row("subagents.maxSpend"), "2.50") &&
           !ok(row("subagents.maxSpend"), "-1") && !ok(row("subagents.maxSpend"), "1.2.3") &&
           !ok(row("subagents.maxSpend"), "abc") && !ok(row("subagents.maxSpend"), ""));
    assert(!ok(row("scopedModels"), "anything"));
    printf("PASS: text rows check their kind\n");
}

static void writes(void) {
    char err[256], *v, *json;
    int valid = -1;
    long long v0 = pic_settings_version(), v1;
    assert(v0 >= 0);
    assert(pic_settings_write(row("compaction.enabled"), "false", err, sizeof err) == 0);
    json = pic_setting("compaction");
    assert(json && strcmp(json, "{\"enabled\":false}") == 0);
    free(json);
    assert(pic_settings_write(row("compaction.reserveTokens"), "5000", err, sizeof err) == 0);
    json = pic_setting("compaction");
    assert(json && strcmp(json, "{\"enabled\":false,\"reserveTokens\":5000}") == 0);
    free(json);
    v = pic_settings_effective(row("compaction.reserveTokens"), &valid);
    assert(strcmp(v, "5000") == 0 && valid == 1);
    free(v);
    v = pic_settings_effective(row("compaction.enabled"), &valid);
    assert(strcmp(v, "false") == 0 && valid == 1);
    free(v);
    assert(pic_settings_write(row("compaction.reserveTokens"), "50x", err, sizeof err) != 0 && strstr(err, "from 0"));
    assert(pic_settings_write(row("compaction.enabled"), NULL, err, sizeof err) == 0);
    json = pic_setting("compaction");
    assert(json && strcmp(json, "{\"reserveTokens\":5000}") == 0);
    free(json);
    v1 = pic_settings_version();
    assert(v1 > v0);
    /* a value written past the list (an older pic, a script) reads as the default, marked not valid */
    assert(pic_setting_set("lapseMode", "sideways") == 0);
    v = pic_settings_effective(row("lapseMode"), &valid);
    assert(strcmp(v, "trim") == 0 && valid == 0);
    free(v);
    assert(pic_setting_set("compaction", "{\"enabled\":\"no\",\"reserveTokens\":1.5}") == 0);
    v = pic_settings_effective(row("compaction.enabled"), &valid);
    assert(strcmp(v, "true") == 0 && valid == 0);
    free(v);
    v = pic_settings_effective(row("compaction.reserveTokens"), &valid);
    assert(strcmp(v, "16384") == 0 && valid == 0);
    free(v);
    v = pic_settings_effective(row("compaction.keepRecentTokens"), &valid);
    assert(strcmp(v, "20000") == 0 && valid == 1);
    free(v);
    /* whole objects: the fields the list knows are checked, others pass */
    assert(pic_settings_check_object("compaction", "{\"keepRecentTokens\":1,\"modelOverrides\":{}}", err, sizeof err) == 0);
    assert(pic_settings_check_object("compaction", "{\"reserveTokens\":\"big\"}", err, sizeof err) != 0);
    assert(pic_settings_check_object("compaction", "{\"enabled\":1}", err, sizeof err) != 0);
    assert(pic_settings_check_object("compaction", "[]", err, sizeof err) != 0);
    assert(pic_settings_check_object("branchSummary", "{\"reserveTokens\":9,\"skipPrompt\":true}", err, sizeof err) == 0);
    assert(pic_settings_check_object("retry", "{\"enabled\":true}", err, sizeof err) == 0);
    assert(pic_settings_check_object("anything", "not json", err, sizeof err) == 0);
    /* the stored text of a plain key, and of a choice with labels */
    assert(pic_settings_write(row("piSessionFiles"), "1", err, sizeof err) == 0);
    v = pic_settings_stored(row("piSessionFiles"));
    assert(v && strcmp(v, "1") == 0);
    free(v);
    v = pic_settings_effective(row("scopedModels"), &valid);
    assert(v && strcmp(v, "") == 0 && valid == 1);
    free(v);
    assert(pic_settings_write(row("scopedModels"), "x", err, sizeof err) != 0);

    /* round-trips, object storage, corrupt fallbacks, trust precedence, and thinking budgets */
    assert(pic_settings_write(row("thinkingBudgets.low"), "4096", err, sizeof err) == 0);
    assert(pic_settings_write(row("thinkingBudgets.high"), "24000", err, sizeof err) == 0);
    json = pic_setting("thinkingBudgets");
    assert(json && strstr(json, "\"low\":4096") && strstr(json, "\"high\":24000"));
    free(json);
    assert(pic_thinking_budget("low", 2048) == 4096);
    assert(pic_thinking_budget("medium", 8192) == 8192); /* 0 = provider fallback */
    assert(pic_thinking_budget("xhigh", 16384) == 24000 && pic_thinking_budget("max", 16384) == 24000);
    assert(pic_settings_check_object("thinkingBudgets", "{\"minimal\":512,\"high\":\"bad\"}", err, sizeof err) != 0);
    assert(pic_setting_set("thinkingBudgets", "{\"low\":\"corrupt\",\"high\":1234}") == 0);
    v = pic_settings_effective(row("thinkingBudgets.low"), &valid);
    assert(strcmp(v, "0") == 0 && valid == 0);
    free(v);
    assert(pic_thinking_budget("low", 2048) == 2048);
    assert(pic_thinking_budget("high", 16384) == 1234);
    assert(pic_setting_set("thinkingBudgets", NULL) == 0);

    assert(pic_settings_write(row("terminal.showTerminalProgress"), "true", err, sizeof err) == 0);
    json = pic_setting("terminal");
    assert(json && strcmp(json, "{\"showTerminalProgress\":true}") == 0);
    free(json);
    assert(pic_settings_bool("terminal.showTerminalProgress") == 1);
    assert(pic_setting_set("terminal", "{\"showTerminalProgress\":\"yes\"}") == 0);
    assert(pic_settings_bool("terminal.showTerminalProgress") == 0);
    assert(pic_setting_set("terminal", NULL) == 0);

    {
        static const char *const pairs[][2] = {
            {"externalEditor", "vi -n"},   {"shellPath", "/bin/sh"},          {"shellCommandPrefix", "set -e"},
            {"steeringMode", "all"},       {"followUpMode", "all"},           {"enableSkillCommands", "false"},
            {"quietStartup", "true"},      {"treeFilterMode", "no-tools"},    {"defaultProjectTrust", "always"},
            {"codemode.mode", "only"},     {"codemode.inlineBudget", "512"},
        };
        for (size_t k = 0; k < sizeof pairs / sizeof pairs[0]; k++) {
            assert(pic_settings_write(row(pairs[k][0]), pairs[k][1], err, sizeof err) == 0);
            v = pic_settings_get(pairs[k][0]);
            assert(v && strcmp(v, pairs[k][1]) == 0);
            free(v);
            assert(pic_settings_write(row(pairs[k][0]), NULL, err, sizeof err) == 0);
        }
    }
    assert(pic_setting_set("codemode.inlineBudget", "-9") == 0);
    assert(pic_settings_long("codemode.inlineBudget", 3000) == 3000);
    assert(pic_setting_set("codemode.inlineBudget", NULL) == 0);

    /* defaultProjectTrust vs saved picu_trust vs --approve / --no-approve override */
    assert(ok(row("quietStartup"), "false") && ok(row("quietStartup"), "header") && ok(row("quietStartup"), "true"));
    assert(pic_project_trusted("/tmp/ws-parity-none") == 0);
    assert(pic_settings_write(row("defaultProjectTrust"), "always", err, sizeof err) == 0);
    assert(pic_project_trusted("/tmp/ws-parity-none") == 1);
    assert(pic_trust_set("/tmp/ws-parity-explicit", 0) == 0);
    assert(pic_project_trusted("/tmp/ws-parity-explicit") == 0);
    pic_trust_override("/tmp/ws-parity-explicit", 1);
    assert(pic_project_trusted("/tmp/ws-parity-explicit") == 1);
    pic_trust_override("/tmp/ws-parity-none", 0);
    assert(pic_project_trusted("/tmp/ws-parity-none") == 0);
    pic_trust_override(NULL, -1);
    assert(pic_settings_write(row("defaultProjectTrust"), NULL, err, sizeof err) == 0);

    printf("PASS: writes go in as the readers take them; a bad stored value reads as the default\n");
}

int main(void) {
    const char *home = getenv("HOME");
    assert(home && strstr(home, "settings-home"));
    every_row();
    defaults_match_the_code();
    text_checks();
    writes();
    pic_userdb_close();
    return 0;
}
