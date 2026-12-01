#!/bin/sh
# Verifies tools/changelog-inc.sh merges changelog.d/YYYY-MM-DD-*.md fragments
# into existing and new date sections in reverse-chronological order, keeps
# deterministic sorted order within a date, and stays within the 3500-byte C
# string chunk limit.
set -eu
cd "$(dirname -- "$0")/../.."
T=$(mktemp -d "${TMPDIR:-/tmp}/pic-changelog.XXXXXX")
trap 'rm -rf -- "$T"' EXIT HUP INT TERM
fail() { printf 'FAIL: changelog: %s\n' "$*" >&2; exit 1; }

# 1. Synthetic CHANGELOG.md + changelog.d/ covering newer, existing, middle, older,
#    multi-fragment sorting, empty fragments, escaping, and >3500-byte chunking.
mkdir -p "$T/changelog.d"
cat > "$T/CHANGELOG.md" <<'EOF'
# Changelog

Notes.

## 2026-12-01

- Existing top entry.

## 2026-11-29

- Older entry with "quotes", backslashes \, and ??! trigraphs.
EOF

pad=$(awk 'BEGIN { for (i = 0; i < 8; i++) printf "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef" }')
printf '\n- Newer date entry.\n  Continuation line.\n\n' > "$T/changelog.d/2026-12-03-newer.md"
printf -- '- First sorted entry on existing date.\n' > "$T/changelog.d/2026-12-01-alpha.md"
printf -- '- Second sorted entry on existing date.\n' > "$T/changelog.d/2026-12-01-beta.md"
printf -- '- Middle date entry.\n' > "$T/changelog.d/2026-11-30-mid.md"
printf -- '- Oldest date entry.\n' > "$T/changelog.d/2026-11-01-old.md"
printf '\n\n' > "$T/changelog.d/2026-10-01-empty.md"
printf '# ignored\n' > "$T/changelog.d/README.md"
# Large bullets (> 4 KB total) to exercise chunk splitting <= 3500 bytes.
for k in 1 2 3 4 5 6; do
    printf -- '- Chunk %s %s\n' "$k" "$pad" >> "$T/changelog.d/2026-11-30-big.md"
done

sh tools/changelog-inc.sh "$T/CHANGELOG.md" > "$T/changelog.inc"

cat > "$T/check.c" <<'EOF'
#include <stdio.h>
#include <string.h>

static const char *const chunks[] = {
#include "changelog.inc"
};

int main(void) {
    size_t n = 0;
    for (size_t i = 0; chunks[i]; i++) {
        size_t len = strlen(chunks[i]);
        if (len > 3500) {
            fprintf(stderr, "chunk %zu is %zu bytes (> 3500)\n", i, len);
            return 1;
        }
        fputs(chunks[i], stdout);
        n++;
    }
    if (n < 2) {
        fprintf(stderr, "expected multiple chunks, got %zu\n", n);
        return 1;
    }
    return 0;
}
EOF

${CC:-cc} -std=c11 -Wall -Wextra -Werror -I"$T" "$T/check.c" -o "$T/check" || fail "generated C failed to compile"
"$T/check" > "$T/merged.md" || fail "chunk limit check failed"

cat > "$T/expected.md" <<EOF
# Changelog

Notes.

## 2026-12-03

- Newer date entry.
  Continuation line.

## 2026-12-01

- First sorted entry on existing date.
- Second sorted entry on existing date.
- Existing top entry.

## 2026-11-30

- Chunk 1 $pad
- Chunk 2 $pad
- Chunk 3 $pad
- Chunk 4 $pad
- Chunk 5 $pad
- Chunk 6 $pad
- Middle date entry.

## 2026-11-29

- Older entry with "quotes", backslashes \, and ??! trigraphs.

## 2026-11-01

- Oldest date entry.
EOF

if ! cmp -s "$T/expected.md" "$T/merged.md"; then
    diff -u "$T/expected.md" "$T/merged.md" >&2 || true
    fail "merged markdown differs from expected"
fi

# 2. Real repository CHANGELOG.md + changelog.d/ also compiles and satisfies <= 3500-byte chunks.
sh tools/changelog-inc.sh CHANGELOG.md > "$T/real.inc"
sed 's/"changelog.inc"/"real.inc"/' "$T/check.c" > "$T/check_real.c"
${CC:-cc} -std=c11 -Wall -Wextra -Werror -I"$T" "$T/check_real.c" -o "$T/check_real" || fail "real changelog.inc failed to compile"
"$T/check_real" > "$T/real.md" || fail "real changelog chunk limit failed"
for f in changelog.d/[0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9]-*.md; do
    [ -f "$f" ] || continue
    line=$(awk 'NF { print; exit }' "$f")
    [ -n "$line" ] || continue
    grep -qF -- "$line" "$T/real.md" || fail "real output missing fragment $f ($line)"
done

printf 'PASS: changelog-inc merges changelog.d fragments cleanly within 3500-byte chunks\n'
