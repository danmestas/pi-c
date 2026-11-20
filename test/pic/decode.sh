#!/bin/sh
# Decodes every recorded stream and compares it with its checked-in summary:
# Messages API streams in streams/, Chat Completions streams in chat-streams/,
# Responses streams in responses-streams/, Gemini streams in gemini-streams/.
# Usage: decode.sh DECODER [--update]
set -eu
decoder=$1
here=$(dirname "$0")
for dir in streams chat-streams responses-streams gemini-streams; do
    mode=
    [ "$dir" = chat-streams ] && mode=--chat
    [ "$dir" = responses-streams ] && mode=--responses
    [ "$dir" = gemini-streams ] && mode=--gemini
    for stream in "$here/$dir"/*.sse; do
        want=${stream%.sse}.want
        if [ "${2:-}" = --update ]; then
            # shellcheck disable=SC2086
            "$decoder" $mode "$stream" > "$want"
            continue
        fi
        # shellcheck disable=SC2086
        if ! "$decoder" $mode "$stream" | cmp -s - "$want"; then
            echo "FAIL $stream" >&2
            # shellcheck disable=SC2086
            "$decoder" $mode "$stream" | diff "$want" - >&2 || true
            exit 1
        fi
    done
done
echo "decode: all recorded streams match"
