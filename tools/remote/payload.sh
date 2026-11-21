#!/bin/sh
# Trusted S0 fixtures only. The system manager bounds this entire process tree.
set -eu
umask 077
[ "$#" -eq 2 ] || exit 1
mode=$1
compiler=$2
# pic keeps user state under $HOME/.pic: keep it inside this run, never the
# account's real home (teardown removes the workspace, not $HOME).
mkdir -p home
export HOME="$PWD/home" PIC_MODEL_CATALOG=offline
failed() {
    status=$?
    [ "$status" -eq 0 ] || printf 'FAIL\n' > result.txt
    # pic mode's objects and binaries are large and reproducible; the logs are
    # the evidence, pass or fail.
    [ "$mode" != pic ] || rm -rf run/obj run/sqlite3 run/vendor_shell.o run/pic run/test_sse run/test_tui run/test_highlight run/decode_stream run/test_http run/test_models run/test_cred run/fake_server run/pty_drive
}
trap failed EXIT
case "$mode" in
    noop) : ;;
    disconnect) /bin/sleep 10 ;;
    timeout) /bin/sleep 30 ;;
    filc)
        [ -x "$compiler" ] || exit 1
        mkdir run
        "$compiler" --version > run/compiler-version.txt
        compile() {
            output=$1
            source=$2
            set -- -O2 -g -std=c11 -Wall -Wextra -Wpedantic -Werror -Wshadow \
                -Wconversion -Wstrict-prototypes -Wmissing-prototypes -Wvla -Wcast-qual \
                test/qualification/fixture.c test/qualification/oracle.c \
                "test/qualification/$source" -o "run/$output"
            printf '%s\n' "$compiler" "$@" > "run/$output.argv"
            "$compiler" "$@"
        }
        compile test_qualification test_qualification.c
        compile test_oracle_mutant test_oracle_mutant.c
        compile replay replay.c
        run/test_qualification
        run/test_oracle_mutant
        run/replay test/fuzz/corpus/empty.bin test/fuzz/corpus/dedup.bin \
            test/fuzz/corpus/admit_commit.bin test/fuzz/corpus/effect_before_receipt.bin \
            test/fuzz/corpus/truncated.bin test/fuzz/corpus/unsafe_interrupt.bin \
            test/fuzz/corpus/retry-after-uncommitted-crash.bin
        ;;
    pic)
        # pic and its suites under Fil-C: every memory error is a crash here.
        [ -x "$compiler" ] || exit 1
        mkdir run run/obj
        "$compiler" --version > run/compiler-version.txt
        vflags="-O1 -g -w -DSQLITE_ENABLE_FTS5 -DSQLITE_ENABLE_MATH_FUNCTIONS -DSQLITE_THREADSAFE=1
            -DSQLITE_OMIT_LOAD_EXTENSION -DHAVE_LIBFOSSIL_CONFIG_H -DWITHOUT_ICONV -DZ_HAVE_UNISTD_H
            -Ivendor/libfossil -Ivendor/zlib"
        brflags="-O1 -g -w -Ivendor/bearssl/inc -Ivendor/bearssl/src -DBR_RDRAND=0 -DBR_USE_URANDOM=0
            -DBR_USE_WIN32_RAND=0 -DBR_USE_UNIX_TIME=0 -DBR_USE_WIN32_TIME=0 -DBR_AES_X86NI=0 -DBR_SSE2=0
            -DBR_POWER8=0"
        warn="-std=c11 -Wall -Wextra -Wpedantic -Werror -Wshadow -Wconversion -Wstrict-prototypes
            -Wmissing-prototypes -Wvla -Wcast-qual -D_DEFAULT_SOURCE -O1 -g"
        # Two compiles at a time (the unit has two CPUs); any failure fails the run.
        pids=
        running=0
        join() { for p in $pids; do wait "$p" || exit 1; done; pids=; running=0; }
        bg() { "$@" & pids="$pids $!"; running=$((running + 1)); [ "$running" -lt 2 ] || join; }
        for src in vendor/libfossil/sqlite3.c vendor/libfossil/libfossil.c vendor/zlib/*.c; do
            # shellcheck disable=SC2086
            bg "$compiler" $vflags -c -o "run/obj/$(printf '%s' "$src" | tr / _).o" "$src"
        done
        for src in vendor/bearssl/src/*.c vendor/bearssl/src/*/*.c; do
            # shellcheck disable=SC2086
            bg "$compiler" $brflags -c -o "run/obj/$(printf '%s' "$src" | tr / _).o" "$src"
        done
        # shellcheck disable=SC2086
        bg "$compiler" $vflags -DSQLITE_HAVE_ZLIB -c -o run/vendor_shell.o vendor/libfossil/shell.c
        join
        # shellcheck disable=SC2086
        "$compiler" -O1 -o run/sqlite3 run/vendor_shell.o run/obj/vendor_libfossil_sqlite3.c.o run/obj/vendor_zlib_*.o -lm -lpthread
        sh test/pic/sqlite3.sh run/sqlite3 vendor/libfossil/sqlite3.h
        PATH="$PWD/run:$PATH"
        SQLITE3="$PWD/run/sqlite3"
        export PATH SQLITE3
        printf 'compiled %s vendored objects\n' "$(ls run/obj | wc -l)"
        inc="-Isrc -isystem vendor/libfossil -isystem vendor/zlib -DHAVE_LIBFOSSIL_CONFIG_H -isystem vendor/bearssl/inc"
        # shellcheck disable=SC2086
        "$compiler" $warn -DPIC_FAULTS $inc -o run/pic src/store.c src/prune.c src/image.c src/loop.c src/compact.c src/events.c src/export_pi.c src/export_html.c src/import_pi.c src/import_claude.c src/tree.c src/commands.c src/rpc.c src/tui/app.c src/tui/width.c src/tui/term.c src/tui/render.c src/tui/editor.c src/tui/fuzzy.c src/tui/atfile.c src/tui/clipboard.c src/tui/view.c src/tui/transcript.c src/tui/viewport.c src/tui/markdown.c src/tui/highlight.c src/tui/theme.c src/tui/themes.c src/tui/keymap.c src/tui/mjson.c src/provider_fake.c \
            src/provider_anthropic.c src/tools.c src/toolpar.c src/search.c src/bash.c src/context.c src/prompts.c src/skills.c src/hooks.c src/procs.c src/ignore.c src/sse.c src/anthropic.c src/http.c src/net.c src/xfer.c src/input.c src/platform.c src/cred.c src/models.c src/userdb.c src/sqlar.c src/catalog.c src/catalog_fetch.c src/transform.c src/openai_chat.c src/provider_http.c src/provider_chat.c src/openai_responses.c src/provider_responses.c src/gemini.c src/provider_gemini.c \
            src/main.c run/obj/*.o -lm -lpthread
        # shellcheck disable=SC2086
        "$compiler" $warn -DPIC_FAULTS $inc -o run/test_hooks test/pic/test_hooks.c src/store.c src/prune.c src/image.c src/loop.c src/compact.c src/events.c src/export_pi.c src/export_html.c src/import_pi.c src/import_claude.c src/tree.c src/commands.c src/rpc.c src/tui/app.c src/tui/width.c src/tui/term.c src/tui/render.c src/tui/editor.c src/tui/fuzzy.c src/tui/atfile.c src/tui/clipboard.c src/tui/view.c src/tui/transcript.c src/tui/viewport.c src/tui/markdown.c src/tui/highlight.c src/tui/theme.c src/tui/themes.c src/tui/keymap.c src/tui/mjson.c src/provider_fake.c \
            src/provider_anthropic.c src/tools.c src/toolpar.c src/search.c src/bash.c src/context.c src/prompts.c src/skills.c src/hooks.c src/procs.c src/ignore.c src/sse.c src/anthropic.c src/http.c src/net.c src/xfer.c src/input.c src/platform.c src/cred.c src/models.c src/userdb.c src/sqlar.c src/catalog.c src/catalog_fetch.c src/transform.c src/openai_chat.c src/provider_http.c src/provider_chat.c src/openai_responses.c src/provider_responses.c src/gemini.c src/provider_gemini.c \
            run/obj/*.o -lm -lpthread
        # shellcheck disable=SC2086
        "$compiler" $warn -Isrc -o run/test_sse test/pic/test_sse.c src/sse.c
        "$compiler" $warn -Isrc -o run/test_highlight test/tui/test_highlight.c src/tui/highlight.c src/tui/width.c
        "$compiler" $warn -Isrc -isystem vendor/libfossil -o run/test_tui test/tui/test_tui.c src/tui/width.c src/tui/term.c src/tui/render.c src/tui/editor.c src/tui/fuzzy.c src/tui/atfile.c src/tui/view.c src/tui/transcript.c src/tui/viewport.c src/tui/markdown.c src/tui/highlight.c src/tui/theme.c src/tui/themes.c src/tui/keymap.c src/tui/mjson.c src/ignore.c src/input.c src/platform.c run/obj/vendor_libfossil_sqlite3.c.o -lm -lpthread
        # shellcheck disable=SC2086
        "$compiler" $warn $inc -o run/decode_stream test/pic/decode_stream.c src/anthropic.c src/openai_chat.c \
            src/openai_responses.c src/gemini.c src/sse.c \
            run/obj/vendor_libfossil_sqlite3.c.o -lm -lpthread
        # shellcheck disable=SC2086
        "$compiler" $warn $inc -o run/test_http test/pic/test_http.c src/http.c src/net.c src/input.c src/platform.c \
            run/obj/vendor_bearssl_src_*.o -lm -lpthread
        # shellcheck disable=SC2086
        "$compiler" $warn $inc -o run/test_files test/pic/test_files.c src/tools.c src/image.c src/net.c src/input.c src/platform.c \
            run/obj/vendor_bearssl_src_*.o -lm -lpthread
        # shellcheck disable=SC2086
        "$compiler" $warn $inc -o run/test_models test/pic/test_models.c src/models.c src/input.c src/platform.c src/catalog.c src/userdb.c src/sqlar.c \
            src/cred.c run/obj/vendor_libfossil_sqlite3.c.o run/obj/vendor_zlib_*.o run/obj/vendor_bearssl_src_*.o -lm -lpthread
        # shellcheck disable=SC2086
        "$compiler" $warn $inc -o run/test_cred test/pic/test_cred.c src/cred.c src/userdb.c src/sqlar.c src/input.c src/platform.c \
            run/obj/vendor_libfossil_sqlite3.c.o run/obj/vendor_libfossil_libfossil.c.o run/obj/vendor_zlib_*.o \
            run/obj/vendor_bearssl_src_*.o -lm -lpthread
        # shellcheck disable=SC2086
        "$compiler" $warn $inc -o run/test_userdb test/pic/test_userdb.c src/userdb.c src/procs.c src/sqlar.c src/input.c src/platform.c \
            run/obj/vendor_libfossil_sqlite3.c.o run/obj/vendor_libfossil_libfossil.c.o run/obj/vendor_zlib_*.o -lm -lpthread
        # shellcheck disable=SC2086
        "$compiler" $warn $inc -o run/test_xfer test/pic/test_xfer.c src/xfer.c src/net.c src/input.c src/platform.c \
            run/obj/vendor_libfossil_sqlite3.c.o run/obj/vendor_libfossil_libfossil.c.o run/obj/vendor_zlib_*.o \
            run/obj/vendor_bearssl_src_*.o -lm -lpthread
        # shellcheck disable=SC2086
        "$compiler" $warn -Isrc -o run/test_prompts test/pic/test_prompts.c src/prompts.c src/input.c src/platform.c
        # shellcheck disable=SC2086
        "$compiler" $warn -Isrc -isystem vendor/libfossil -o run/test_skills test/pic/test_skills.c src/skills.c src/ignore.c src/prompts.c src/input.c src/platform.c run/obj/vendor_libfossil_sqlite3.c.o -lm -lpthread
        "$compiler" -std=c11 -Wall -Wextra -Werror -D_DEFAULT_SOURCE -O1 -o run/fake_server test/pic/fake_server.c
        "$compiler" -std=c11 -Wall -Wextra -Werror -D_DEFAULT_SOURCE -D_XOPEN_SOURCE=600 -O1 -o run/pty_drive test/tui/pty_drive.c
        printf 'built pic and its tests\n'
        run/test_sse
        run/test_tui
        run/test_highlight
        sh test/pic/decode.sh run/decode_stream
        run/test_http
        run/test_files
        run/test_models
        mkdir run/userdb-home run/xfer-home run/cred-home
        HOME="$PWD/run/userdb-home" run/test_userdb
        HOME="$PWD/run/cred-home" run/test_cred
        HOME="$PWD/run/xfer-home" run/test_xfer
        run/test_prompts
        run/test_skills
        run/test_hooks
        PIC="$PWD/run/pic" sh test/pic/crash.sh
        PIC="$PWD/run/pic" sh test/pic/tools.sh
        PIC="$PWD/run/pic" sh test/pic/migrate.sh
        PIC="$PWD/run/pic" SERVER="$PWD/run/fake_server" sh test/pic/sessions.sh
        PIC="$PWD/run/pic" SERVER="$PWD/run/fake_server" sh test/pic/compact.sh
        PIC="$PWD/run/pic" SERVER="$PWD/run/fake_server" sh test/pic/branch.sh
        PIC="$PWD/run/pic" SERVER="$PWD/run/fake_server" sh test/pic/compact_settings.sh
        PIC="$PWD/run/pic" SERVER="$PWD/run/fake_server" sh test/pic/events.sh
        PIC="$PWD/run/pic" SERVER="$PWD/run/fake_server" sh test/pic/interrupt.sh
        PIC="$PWD/run/pic" SERVER="$PWD/run/fake_server" sh test/pic/steer.sh
        PIC="$PWD/run/pic" SERVER="$PWD/run/fake_server" sh test/pic/rpc.sh
        PIC="$PWD/run/pic" SERVER="$PWD/run/fake_server" sh test/pic/images.sh
        PIC="$PWD/run/pic" SERVER="$PWD/run/fake_server" sh test/pic/bash.sh
        PIC="$PWD/run/pic" SERVER="$PWD/run/fake_server" sh test/pic/chat.sh
        PIC="$PWD/run/pic" sh test/pic/export_pi.sh
        PIC="$PWD/run/pic" SERVER="$PWD/run/fake_server" sh test/pic/import_claude.sh
        PIC="$PWD/run/pic" sh test/pic/slash.sh
        PIC="$PWD/run/pic" sh test/pic/projects.sh
        PIC="$PWD/run/pic" SERVER="$PWD/run/fake_server" sh test/pic/prompts.sh
        PIC="$PWD/run/pic" SERVER="$PWD/run/fake_server" sh test/pic/skills.sh
        PIC="$PWD/run/pic" SERVER="$PWD/run/fake_server" sh test/pic/hooks.sh
        PIC="$PWD/run/pic" SERVER="$PWD/run/fake_server" sh test/pic/catalog.sh
        PIC="$PWD/run/pic" SERVER="$PWD/run/fake_server" sh test/pic/provider.sh
        PIC="$PWD/run/pic" SERVER="$PWD/run/fake_server" sh test/pic/cost.sh
        PIC="$PWD/run/pic" SERVER="$PWD/run/fake_server" sh test/pic/bench.sh
        PIC="$PWD/run/pic" SERVER="$PWD/run/fake_server" sh test/pic/print.sh
        PIC="$PWD/run/pic" SERVER="$PWD/run/fake_server" DRIVE="$PWD/run/pty_drive" sh test/pic/creds.sh
        PIC="$PWD/run/pic" SERVER="$PWD/run/fake_server" sh test/pic/parallel.sh
        PIC="$PWD/run/pic" SERVER="$PWD/run/fake_server" DRIVE="$PWD/run/pty_drive" sh test/tui/search.sh
        ;;
    *) exit 1 ;;
esac
printf 'PASS\n' > result.txt
printf 'payload: %s complete\n' "$mode"
