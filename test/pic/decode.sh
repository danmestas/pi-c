#!/bin/sh
# Decodes every recorded stream and compares it with its checked-in summary.
# Usage: decode.sh DECODER [--update]
set -eu
decoder=$1
dir=$(dirname "$0")/streams
for stream in "$dir"/*.sse; do
    want=${stream%.sse}.want
    if [ "${2:-}" = --update ]; then
        "$decoder" "$stream" > "$want"
        continue
    fi
    if ! "$decoder" "$stream" | cmp -s - "$want"; then
        echo "FAIL $stream" >&2
        "$decoder" "$stream" | diff "$want" - >&2 || true
        exit 1
    fi
done
echo "decode: all recorded streams match"
