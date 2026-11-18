#!/bin/sh
# Trusted S0 fixtures only. The system manager bounds this entire process tree.
set -eu
umask 077
[ "$#" -eq 2 ] || exit 1
mode=$1
compiler=$2
failed() {
    status=$?
    [ "$status" -eq 0 ] || printf 'FAIL\n' > result.txt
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
    *) exit 1 ;;
esac
printf 'PASS\n' > result.txt
printf 'payload: %s complete\n' "$mode"
