#!/bin/sh
# CHANGELOG.md (plus any changelog.d/YYYY-MM-DD-*.md fragments) as C, for
# src/changelog.inc: the text pic's /changelog shows, compiled in so the binary
# needs no file. The text is the elements of a NULL-terminated array of chunks
# of at most 3500 bytes, split at line ends (C11 promises string literals of
# 4095 bytes); the reader joins them.
set -eu
cl=${1:-CHANGELOG.md}
fragdir=${2:-$(dirname -- "$cl")/changelog.d}

{
    if [ -d "$fragdir" ]; then
        for f in "$fragdir"/[0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9]-*.md; do
            [ -f "$f" ] || continue
            printf '%s\n' "$f"
        done | LC_ALL=C sort | while IFS= read -r f; do
            b=$(basename -- "$f")
            d=$(printf '%s' "$b" | cut -c1-10)
            LC_ALL=C awk -v d="$d" '
                { sub(/\r$/, "") }
                /^[[:space:]]*$/ { blank[++nb] = $0; next }
                {
                    if (started) for (i = 1; i <= nb; i++) printf "F\t%s\t%s\n", d, blank[i]
                    nb = 0; started = 1
                    printf "F\t%s\t%s\n", d, $0
                }
            ' "$f"
        done
    fi
    printf 'S\n'
    cat "$cl"
} | LC_ALL=C awk '
    function esc_c(s) {
        gsub(/\\/, "\\\\", s)
        gsub(/"/, "\\\"", s)
        gsub(/\?\?/, "?\\?", s)
        return s
    }
    function emit_line(line,    raw_len, piece) {
        while (length(line) + 1 > 3500) {
            piece = substr(line, 1, 3500)
            line = substr(line, 3501)
            if (size > 0) {
                printf ",\n"
                size = 0
            }
            printf "\"%s\",\n", esc_c(piece)
            last_blank = 0
        }
        raw_len = length(line) + 1
        if (size > 0 && size + raw_len > 3500) {
            printf ",\n"
            size = 0
        }
        printf "%s\"%s\\n\"", (size == 0 ? "" : "\n"), esc_c(line)
        size += raw_len
        last_blank = (line == "")
    }
    function emit_section(d, trailing_blank,    i) {
        if (!last_blank) emit_line("")
        emit_line("## " d)
        emit_line("")
        for (i = 1; i <= frag_n[d]; i++) {
            emit_line(frag_lines[d, i])
        }
        if (trailing_blank) emit_line("")
        emitted[d] = 1
    }
    function sort_dates_desc(    i, j, tmp) {
        for (i = 1; i <= ndates; i++) {
            for (j = i + 1; j <= ndates; j++) {
                if (dates[j] > dates[i]) {
                    tmp = dates[i]; dates[i] = dates[j]; dates[j] = tmp
                }
            }
        }
    }
    BEGIN {
        print "/* Generated from CHANGELOG.md by tools/changelog-inc.sh; do not edit. */"
        size = 0
        in_cl = 0
        ndates = 0
        last_blank = 1
        skip_blanks = 0
    }
    !in_cl {
        if ($0 == "S") {
            in_cl = 1
            sort_dates_desc()
            next
        }
        if (substr($0, 1, 2) == "F\t") {
            d = substr($0, 3, 10)
            text = substr($0, 14)
            if (!(d in seen_date)) {
                seen_date[d] = 1
                dates[++ndates] = d
            }
            frag_lines[d, ++frag_n[d]] = text
        }
        next
    }
    { sub(/\r$/, "") }
    /^## [0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9]([[:space:]]|$)/ {
        if (skip_blanks && !last_blank) emit_line("")
        skip_blanks = 0
        sec_d = substr($0, 4, 10)
        for (k = 1; k <= ndates; k++) {
            if (!(dates[k] in emitted) && dates[k] > sec_d) {
                emit_section(dates[k], 1)
            }
        }
        emit_line($0)
        if ((sec_d in seen_date) && !(sec_d in emitted)) {
            emit_line("")
            for (i = 1; i <= frag_n[sec_d]; i++) {
                emit_line(frag_lines[sec_d, i])
            }
            emitted[sec_d] = 1
            skip_blanks = 1
        }
        next
    }
    {
        if (skip_blanks && $0 ~ /^[[:space:]]*$/) next
        skip_blanks = 0
        emit_line($0)
    }
    END {
        for (k = 1; k <= ndates; k++) {
            if (!(dates[k] in emitted)) {
                emit_section(dates[k], 0)
            }
        }
        printf ",\nNULL\n"
    }
'
