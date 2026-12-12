#!/bin/sh
# Selects Make targets for landing CI from QUARRY_CHANGED (a file path with one
# path per line, or newline/space-separated paths). Fails safe to test-pic-ci-run
# when QUARRY_CHANGED is unset/empty or touches core/shared/unmapped paths.
#
#   sh tools/ci-select.sh              print Make targets to run
#   sh tools/ci-select.sh --explain    print mode, fuzz decision, and targets
#   sh tools/ci-select.sh --fuzz       exit 0 if fuzz smoke should run, else 1
#   sh tools/ci-select.sh --selftest   verify routing and that targets exist in Makefile
set -eu
SELF=$(cd "$(dirname -- "$0")" && pwd)/$(basename -- "$0")
ROOT=${CI_SELECT_ROOT:-$(cd "$(dirname -- "$0")/.." && pwd)}
cd "$ROOT"

CORE_TARGETS="test-docs test-standalone test-capacity \
test-sse test-tui test-clipboard test-highlight test-decode test-http test-webpush \
test-files test-models test-userdb test-settings test-cred test-keyhealth test-noise test-comparators test-remote-isolation \
test-oauth test-xfer test-prompts test-skills test-hooks test-adapter test-mcp \
test-mcp-oauth test-acp test-subagent test-sqlite3 test-smoke-run run-amal-print"

TUI_DEV_TARGETS="run-tui_session-dev run-tui_editor-dev run-tui_screen-dev run-tui_recovery-dev \
run-paste-dev run-tui_images-dev run-themes-dev run-search-dev run-settings-dev run-replies-dev run-mouse-dev \
run-links-dev run-share-dev run-footerclick-dev run-keyprompt-dev run-auth-dev run-mcptui-dev \
run-keyprobe-dev run-modelpick-dev run-lastmodel-dev run-rc-dev run-permtui-dev run-agentsportal-dev run-loop-dev \
run-update-dev run-ergo-dev"

REMOTE_DEV_TARGETS="run-remote_pair-dev run-remote_session-dev run-remote_fork-dev \
run-remote_folders-dev run-remote_files-dev run-remote_notify-dev run-remote_ops-dev \
run-remote_stream-dev run-remote-soak-dev run-remote-interop-dev run-agent-dev run-rc-dev"

# Lookup script path in Makefile PIC_SCRIPTS -> echoes script name(s)
script_name_for_path() {
    awk -v target="$1" '
        /^PIC_SCRIPTS :=/ { on = 1 }
        on {
            line = $0
            sub(/^PIC_SCRIPTS :=[[:space:]]*/, "", line)
            cont = (line ~ /\\$/)
            sub(/\\$/, "", line)
            n = split(line, a, /[[:space:]]+/)
            for (i = 1; i <= n; i++) {
                if (a[i] ~ /:/) {
                    split(a[i], kv, /:/)
                    if (kv[2] == target) {
                        gsub(/!/, "", kv[1])
                        print kv[1]
                    }
                }
            }
            if (!cont) on = 0
        }
    ' "$ROOT/Makefile"
}

read_changed() {
    val=${QUARRY_CHANGED:-}
    [ -n "$val" ] || return 0
    is_path_file=0
    if [ -f "$val" ]; then
        vbase=$(basename -- "$val")
        vdir=$(cd "$(dirname -- "$val")" 2>/dev/null && pwd || true)
        vabs="${vdir:+$vdir/}$vbase"
        case "$vbase" in
            quarry-changed*|*.changed) is_path_file=1 ;;
            *)
                case "$vabs" in
                    "$ROOT"/*) is_path_file=0 ;;
                    *) is_path_file=1 ;;
                esac
                ;;
        esac
    fi
    if [ "$is_path_file" = 1 ]; then
        tr '\r\n\t ' '\n\n\n\n' < "$val"
    else
        printf '%s\n' "$val" | tr '\r\n\t ' '\n\n\n\n'
    fi | sed -e 's|^\./||' -e '/^$/d'
}

mode=scoped
reason=""
need_fuzz=0
targets=$CORE_TARGETS

add_targets() {
    for t in "$@"; do
        case " $targets " in
            *" $t "*) ;;
            *) targets="$targets $t" ;;
        esac
    done
}

analyze() {
    changed=$(read_changed)
    if [ -z "$changed" ]; then
        mode=full
        need_fuzz=1
        reason="QUARRY_CHANGED unset or empty"
        targets="test-pic-ci-run"
        return 0
    fi
    while IFS= read -r p; do
        [ -n "$p" ] || continue
        matched=0
        case "$p" in
            src/main.c|src/loop.c|src/store.c|src/pic.h|src/platform.*|src/input.*|src/procs.*|src/sqlar.*|src/policy.h|test/tui/pty_drive*|Makefile|ci/test.yml|tools/ci-select.sh|vendor/*)
                mode=full
                need_fuzz=1
                reason="core/build file changed: $p"
                targets="test-pic-ci-run"
                return 0
                ;;
        esac
        case "$p" in
            docs/*|README.md|CHANGELOG.md|changelog.d/*|AGENTS.md|ci/tiers.*|test/pic/docs.*|test/pic/changelog.sh|test/pic/tiers.sh)
                matched=1
                ;;
        esac
        case "$p" in
            src/tui/*|test/tui/*)
                matched=1
                need_fuzz=1
                # shellcheck disable=SC2086
                add_targets $TUI_DEV_TARGETS run-replies-rel
                ;;
        esac
        case "$p" in
            src/tui/remote.*)
                matched=1
                # shellcheck disable=SC2086
                add_targets $REMOTE_DEV_TARGETS run-remote_pair-rel
                ;;
        esac
        case "$p" in
            src/remote*|src/noise*|src/webpush*|test/pic/remote*|test/pic/fake_relay*|test/pic/fake_phone*|tools/remote-vectors*|tools/noise-prekey-vectors*)
                matched=1
                # shellcheck disable=SC2086
                add_targets $REMOTE_DEV_TARGETS run-remote_pair-rel
                ;;
        esac
        case "$p" in
            src/mcp*|test/pic/mcp*|test/pic/fake_mcp*|test/pic/fake_oauth*|test/tui/mcp.sh)
                matched=1
                add_targets run-mcp-dev run-mcpreach-dev run-mcpmore-dev run-mcpoauth-dev run-mcptui-dev run-toolsearch-dev run-codemode-dev
                ;;
        esac
        case "$p" in
            src/acp*|src/subagent*|test/pic/acp*|test/pic/fake_acp*|test/pic/test_acp*|test/pic/subagents*|test/pic/test_subagent*|tools/pic-acp-sidecar.py)
                matched=1
                add_targets run-acp-dev run-acp-serve-dev run-subagents-dev run-agentsportal-dev
                ;;
        esac
        case "$p" in
            src/tools.c|src/toolpar.*|src/toolreg.*|src/bash.c|src/ignore.*|src/search.*|src/filelog.c|src/rewind*|src/codemode*|src/jsengine*|src/toolsearch*)
                matched=1
                add_targets run-tools-dev run-bash-dev run-parallel-dev run-rewind-dev run-toolset-dev run-codemode-dev run-toolsearch-dev run-amal-tools run-engines
                ;;
        esac
        case "$p" in
            src/alpha*|test/pic/alpha.sh)
                add_targets run-alpha-dev
                ;;
            src/rosetta*|test/pic/rosetta.sh)
                matched=1
                add_targets run-rosetta-dev
                ;;
            src/webfetch*|src/websearch*|src/htmltext*|src/stripctl.h|test/pic/web*)
                matched=1
                need_fuzz=1
                add_targets run-webfetch-dev run-websearch-dev run-websearchnative-dev
                ;;
        esac
        case "$p" in
            src/provider_*|src/anthropic.*|src/openai_*|src/gemini.*|src/sse.*|src/http.*|src/net.*|src/xfer.*|src/model*|src/catalog*|src/endpoints*|src/transform.c)
                matched=1
                need_fuzz=1
                add_targets run-provider-dev run-endpoints-dev run-modelchoice-dev run-sessionmodel-dev run-oauth-dev
                ;;
        esac
        case "$p" in
            src/http.*|src/net.*)
                matched=1
                need_fuzz=1
                # shellcheck disable=SC2086
                add_targets $REMOTE_DEV_TARGETS run-webfetch-dev run-websearch-dev run-websearchnative-dev run-mcpoauth-dev
                ;;
        esac
        case "$p" in
            src/cred.*|src/oauth*|src/key*|src/userdb.*)
                matched=1
                add_targets run-creds-dev run-keysource-dev run-keys-dev run-keyexpiry-dev run-authcmd-dev run-oauth-dev run-probes-dev run-keyprobe-dev run-keyprompt-dev run-auth-dev
                ;;
        esac
        case "$p" in
            src/cred.*|src/userdb.*)
                matched=1
                add_targets run-remote_pair-dev run-remote_folders-dev run-remote_ops-dev run-mcpoauth-dev run-tui_recovery-dev run-tui_session-dev
                ;;
        esac
        case "$p" in
            src/import_*|src/export_*|src/share.*|src/tree.c|src/compact*)
                matched=1
                add_targets run-import_pi-dev run-import_claude-dev run-export_pi-dev run-share-dev run-branch-dev run-compact-dev run-compact_settings-dev
                ;;
        esac
        case "$p" in
            src/settings*|src/skills*|src/prompts*|src/hooks*|src/context*|src/perm*)
                matched=1
                add_targets run-settings-dev run-skills-dev run-prompts-dev run-hooks-dev run-perms-dev run-permtui-dev run-cliflags-dev
                ;;
        esac
        case "$p" in
            src/settings*|src/skills*|src/prompts*|src/hooks*|src/perm*)
                matched=1
                add_targets run-tui_session-dev run-tui_screen-dev run-tui_recovery-dev run-remote_folders-dev run-remote_notify-dev
                ;;
        esac
        case "$p" in
            src/peer*|src/wake*|src/monitor*|src/goal*|src/inbox*|src/ask*|src/attach*)
                matched=1
                add_targets run-grapevine-dev run-grapevine-rel run-shared-dev run-wake-dev run-monitor-dev run-goal-dev run-ask-dev run-loop-dev
                ;;
        esac
        case "$p" in
            src/ask.*|src/inbox.*|src/wake.*|src/attach.*)
                matched=1
                add_targets run-remote_notify-dev run-remote_session-dev run-tui_recovery-dev
                ;;
        esac
        case "$p" in
            src/rpc*|src/events*|src/commands*)
                matched=1
                add_targets run-rpc-dev run-events-dev run-steer-dev run-cliflags-dev
                ;;
        esac
        case "$p" in
            test/pic/*.sh|test/tui/*.sh)
                sname=$(script_name_for_path "$p")
                if [ -n "$sname" ]; then
                    matched=1
                    for sn in $sname; do
                        add_targets "run-${sn}-dev" "run-${sn}-rel"
                    done
                fi
                ;;
        esac
        case "$p" in
            test/fuzz/*)
                matched=1
                need_fuzz=1
                ;;
        esac
        if [ "$matched" = 0 ]; then
            mode=full
            need_fuzz=1
            reason="unmapped path changed: $p"
            targets="test-pic-ci-run"
            return 0
        fi
    done <<EOF
$changed
EOF
    reason="matched changed paths"
}

selftest() {
    T=$(mktemp -d "${TMPDIR:-/tmp}/pic-ciselect.XXXXXX")
    trap 'rm -rf -- "$T"' EXIT HUP INT TERM
    fail() { printf 'FAIL: ci-select selftest: %s\n' "$*" >&2; exit 1; }

    check_case() {
        cname=$1 qval=$2 want_mode=$3 want_fuzz=$4 want_has=$5 want_lacks=$6
        got=$(QUARRY_CHANGED=$qval sh "$SELF")
        fz=0
        QUARRY_CHANGED=$qval sh "$SELF" --fuzz || fz=1
        [ "$fz" = "$want_fuzz" ] || fail "$cname: fuzz=$fz want $want_fuzz"
        if [ "$want_mode" = full ]; then
            [ "$got" = "test-pic-ci-run" ] || fail "$cname: expected test-pic-ci-run, got: $got"
        else
            [ "$got" != "test-pic-ci-run" ] || fail "$cname: unexpected full fallback"
            for t in $want_has; do
                case " $got " in *" $t "*) ;; *) fail "$cname: missing target $t in: $got" ;; esac
            done
            for t in $want_lacks; do
                case " $got " in *" $t "*) fail "$cname: unexpected target $t in: $got" ;; *) ;; esac
            done
        fi
        # Every emitted target must exist in Makefile.
        env -u MAKEFLAGS -u MFLAGS "${MAKE:-make}" -n -C "$ROOT" $got > /dev/null 2>&1 ||
            fail "$cname: Makefile rejected emitted target(s): $got"
        printf 'ok   %s\n' "$cname"
    }

    check_case unset "" full 0 "test-pic-ci-run" ""
    : > "$T/empty.changed"
    check_case empty-file "$T/empty.changed" full 0 "test-pic-ci-run" ""
    check_case docs-only "docs/dev/landing.md changelog.d/2026-12-01-ci-velocity.md ci/tiers.tsv README.md AGENTS.md" scoped 1 "test-docs test-smoke-run run-amal-print" "run-remote_pair-dev run-tui_session-dev"
    printf 'src/tui/editor.c\ntest/tui/ergo.sh\n' > "$T/tui.changed"
    check_case tui-file "$T/tui.changed" scoped 0 "run-tui_session-dev run-tui_screen-dev run-replies-rel run-ergo-dev run-ergo-rel" "run-remote_pair-dev run-mcp-dev"
    check_case mcp-only "src/mcp.c test/pic/mcp_reach.sh" scoped 1 "run-mcp-dev run-mcpreach-dev run-mcpreach-rel run-mcptui-dev run-toolsearch-dev" "run-remote_pair-dev run-tui_session-dev"
    check_case acp-only "src/acp.c test/pic/acp.sh" scoped 1 "test-acp run-acp-dev run-acp-rel" "run-remote_pair-dev run-tui_session-dev"
    check_case remote-only "src/remote.c" scoped 1 "run-remote_pair-dev run-remote_stream-dev run-remote-soak-dev run-remote-interop-dev run-agent-dev run-rc-dev run-remote_pair-rel" "run-tui_session-dev run-mcp-dev"
    check_case tui-remote "src/tui/remote.c" scoped 0 "run-tui_session-dev run-remote_pair-dev run-rc-dev run-replies-rel" "run-mcp-dev"
    check_case provider-fuzz "src/anthropic.c" scoped 0 "run-provider-dev run-endpoints-dev" "run-remote_pair-dev"
    check_case http-net "src/http.c" scoped 0 "run-provider-dev run-remote_pair-dev run-remote_stream-dev run-webfetch-dev run-websearch-dev run-websearchnative-dev run-mcpoauth-dev" "run-tui_editor-dev"
    check_case cred-userdb "src/userdb.c" scoped 1 "run-creds-dev run-remote_pair-dev run-remote_folders-dev run-remote_ops-dev run-mcpoauth-dev run-tui_recovery-dev run-tui_session-dev" "run-webfetch-dev"
    check_case ask-inbox-wake "src/ask.c" scoped 1 "run-grapevine-dev run-ask-dev run-remote_notify-dev run-remote_session-dev run-tui_recovery-dev" "run-webfetch-dev"
    check_case settings-skills "src/settings.c" scoped 1 "run-settings-dev run-tui_session-dev run-tui_screen-dev run-tui_recovery-dev run-remote_folders-dev run-remote_notify-dev" "run-webfetch-dev"
    check_case additive "src/webfetch.c src/rpc.c" scoped 0 "run-webfetch-dev run-websearch-dev run-rpc-dev run-events-dev run-steer-dev" "run-remote_pair-dev"
    check_case core-fallback "src/store.c docs/dev/landing.md" full 0 "test-pic-ci-run" ""
    check_case pty-drive-fallback "test/tui/pty_drive.c" full 0 "test-pic-ci-run" ""
    check_case unmapped-fallback "unknown/new_thing.txt" full 0 "test-pic-ci-run" ""

    printf 'PASS: ci-select routes QUARRY_CHANGED paths cleanly and matches Makefile targets\n'
}

case "${1:-}" in
    --selftest) selftest; exit 0 ;;
    --fuzz)
        analyze
        [ "$need_fuzz" = 1 ]
        ;;
    --explain)
        analyze
        printf 'ci-select: mode=%s fuzz=%s (%s)\n' "$mode" "$need_fuzz" "$reason"
        if [ -n "${QUARRY_CHANGED:-}" ]; then
            printf 'ci-select: changed:'
            read_changed | while IFS= read -r p; do printf ' %s' "$p"; done
            printf '\n'
        fi
        printf 'ci-select: targets: %s\n' "$targets"
        ;;
    '')
        analyze
        printf '%s\n' "$targets"
        ;;
    *)
        printf 'usage: sh tools/ci-select.sh [--explain | --fuzz | --selftest]\n' >&2
        exit 2
        ;;
esac
