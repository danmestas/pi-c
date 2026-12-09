#!/bin/sh
# Skills through the command line: skill folders symlinked into ~/.pic/skills
# are listed in the system prompt the server receives, the workspace's only
# once it is trusted, /skill:name expands in pic ask and pic chat, a skill
# that vanished (a dangling symlink) is not listed, and pic skills lists them.
set -eu
PIC=${PIC:?set PIC to the pic binary}
SERVER=${SERVER:?set SERVER to the fake_server binary}
S=$(cd "$(dirname "$0")/streams" && pwd)
T=$(mktemp -d "${TMPDIR:-/tmp}/pic-skills.XXXXXX")
spid=
cleanup() { [ -n "$spid" ] && kill "$spid" 2>/dev/null || :; rm -rf -- "$T"; }
trap cleanup EXIT HUP INT TERM
fail() { printf 'FAIL: %s\n' "$*" >&2; exit 1; }
export HOME="$T/home" ANTHROPIC_API_KEY=pic-skills-test-key PIC_PI_EXPORT=0 PIC_MODEL_CATALOG=offline
mkdir -p "$T/ws/.pic/skills" "$T/log" "$HOME/.pic/skills" "$T/store/alpha" "$T/store/beta" "$T/store/proj"
# Exact request shapes below: prompt caching (provider.sh) is off here.
"$PIC" settings cacheRetention none > /dev/null
"$SERVER" "$T/port" "$T/log" 120 "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse" \
    "sse:$S/text.sse" "sse:$S/text.sse" "sse:$S/text.sse" &
spid=$!
i=0
while [ ! -s "$T/port" ]; do i=$((i + 1)); [ "$i" -lt 600 ] || fail "server"; sleep 0.05; done
printf '{"providers":{"fake":{"baseUrl":"http://127.0.0.1:%s","api":"anthropic-messages","apiKey":"$ANTHROPIC_API_KEY","models":[{"id":"m"}]}}}' \
    "$(cat "$T/port")" > "$T/models.json"
export PIC_MODELS_FILE="$T/models.json"
pic() { "$PIC" --db "$T/j" --workspace "$T/ws" --model fake/m "$@"; }
has() { grep -qF -- "$2" "$T/log/$1.req" || fail "request $1 lacks: $2 ($(cut -c1-300 "$T/log/$1.req"))"; }
lacks() { ! grep -qF -- "$2" "$T/log/$1.req" || fail "request $1 has: $2"; }

printf -- '---\nname: alpha\ndescription: Alpha does <things> & more\n---\n\n# Alpha\nDo alpha steps.\n' > "$T/store/alpha/SKILL.md"
printf -- '---\ndescription: Beta is command only\ndisable-model-invocation: true\n---\nBeta steps\n' > "$T/store/beta/SKILL.md"
printf -- '---\ndescription: Project skill\n---\nProject steps\n' > "$T/store/proj/SKILL.md"
ln -s "$T/store/alpha" "$HOME/.pic/skills/alpha"
ln -s "$T/store/beta" "$HOME/.pic/skills/beta"
ln -s "$T/store/proj" "$T/ws/.pic/skills/proj"

pic ask 'hello' > /dev/null 2>&1 || fail "ask hello"
has 1 'The following skills provide specialized instructions for specific tasks.\nUse the read tool to load'
has 1 '<available_skills>\n  <skill>\n    <name>alpha</name>\n    <description>Alpha does &lt;things&gt; &amp; more</description>\n    <location>'
has 1 "$HOME/.pic/skills/alpha/SKILL.md</location>"
lacks 1 '<name>beta</name>'
lacks 1 '<name>proj</name>'
printf 'PASS: symlinked user skills are listed in the system prompt, a hidden one is not\n'

pic ask 'hello again' > /dev/null 2>&1 || fail "ask untrusted"
lacks 2 '<name>proj</name>'
pic trust yes > /dev/null
pic ask 'hello once more' > /dev/null 2>&1 || fail "ask trusted"
has 3 '<name>proj</name>'
printf 'PASS: a project skill is listed only once the workspace is trusted\n'

pic ask '/skill:alpha fix the bug' > /dev/null 2>&1 || fail "ask skill"
has 4 "<skill name=\\\"alpha\\\" location=\\\"$HOME/.pic/skills/alpha/SKILL.md\\\">\\nReferences are relative to $HOME/.pic/skills/alpha.\\n\\n# Alpha\\nDo alpha steps.\\n</skill>\\n\\nfix the bug"
lacks 4 'description: Alpha'
printf 'PASS: /skill:name expands in pic ask, frontmatter stripped, arguments after\n'

printf '/skill:beta\n' | pic chat > "$T/chat.out" 2>&1 || fail "chat: $(cat "$T/chat.out")"
has 5 '<skill name=\"beta\"'
has 5 'Beta steps\n</skill>'
printf 'PASS: pic chat expands a hidden skill\n'

pic skills > "$T/list" 2>&1 || fail "skills"
[ "$(wc -l < "$T/list" | tr -d ' ')" = 3 ] || fail "skills list: $(cat "$T/list")"
grep -q "^alpha	user	Alpha does <things> & more	$HOME/.pic/skills/alpha/SKILL.md\$" "$T/list" || fail "skills row: $(cat "$T/list")"
grep -q '^proj	project	Project skill	' "$T/list" || fail "skills project row"
pic skills --json | grep -q '"name":"beta","scope":"user","description":"Beta is command only","path":".*","disableModelInvocation":true' \
    || fail "skills --json"
printf 'PASS: pic skills lists name, scope, description, path\n'

rm -rf "$T/store/alpha"
pic skills > "$T/list" 2>&1 || fail "skills after vanish"
! grep -q '^alpha' "$T/list" || fail "a vanished skill is listed"
pic ask '/skill:alpha later' > /dev/null 2>&1 || fail "ask vanished"
has 6 '/skill:alpha later'
lacks 6 '<name>alpha</name>'
printf 'PASS: a vanished skill is skipped, and its command passes through\n'

# Ignore files, as Pi: .gitignore/.ignore/.fdignore in the skills folder (and
# nested ones) hide skill folders; negation brings one back.
mkdir -p "$T/store/hidden" "$T/store/shown" "$T/store/loud"
printf -- '---\ndescription: Hidden\n---\nx\n' > "$T/store/hidden/SKILL.md"
printf -- '---\ndescription: Shown\n---\nx\n' > "$T/store/shown/SKILL.md"
printf -- '---\ndescription: Loud\n---\nx\n' > "$T/store/loud/SKILL.md"
ln -s "$T/store/hidden" "$HOME/.pic/skills/hidden"
ln -s "$T/store/shown" "$HOME/.pic/skills/shown"
ln -s "$T/store/loud" "$HOME/.pic/skills/loud"
printf '# a comment\nhid*/\nloud\n!loud\n' > "$HOME/.pic/skills/.gitignore"
pic skills > "$T/list" 2>&1 || fail "skills with ignore"
! grep -q '^hidden' "$T/list" || fail "an ignored skill is listed: $(cat "$T/list")"
grep -q '^shown	' "$T/list" || fail "a skill not ignored is missing"
grep -q '^loud	' "$T/list" || fail "a negated skill is missing"
printf 'PASS: an ignored skill folder is not listed, negation restores one\n'

# Fossil/zit ignore files: .zitignore (gitignore dialect), .fslignore (Fossil globs, relative to
# its folder) and the root's .fossil-settings/ignore-glob.
for n in zitgone fslgone settgone; do
    mkdir -p "$T/store/$n"
    printf -- '---\ndescription: Gone\n---\nx\n' > "$T/store/$n/SKILL.md"
    ln -s "$T/store/$n" "$HOME/.pic/skills/$n"
done
printf 'zitgone/\n' > "$HOME/.pic/skills/.zitignore"
printf 'x, "fslgone"\n' > "$HOME/.pic/skills/.fslignore"
mkdir -p "$HOME/.pic/skills/.fossil-settings"
printf 'settgone\n' > "$HOME/.pic/skills/.fossil-settings/ignore-glob"
pic skills > "$T/list" 2>&1 || fail "skills with fossil ignore"
for n in zitgone fslgone settgone; do
    ! grep -q "^$n" "$T/list" || fail "$n is listed despite its ignore file: $(cat "$T/list")"
done
grep -q '^shown	' "$T/list" || fail "a skill not ignored went missing"
printf 'PASS: .zitignore, .fslignore and the ignore-glob setting hide skill folders\n'

# Use and the budget as the command line shows them: a model's read of a skill's file counts as a
# use, the budget's warning goes to stderr (in print and JSON modes too) and is silent when
# everything fits. test_skills.c holds the listing's arithmetic.
SQL=${SQLITE3:-sqlite3}
kill "$spid" 2>/dev/null || :
mkdir -p "$T/log2"
sed -e 's|"name":"write"|"name":"read"|' \
    -e "s|{\\\\\"path\\\\\": \\\\\"notes.txt\\\\\", |{\\\\\"path\\\\\": \\\\\"$HOME/.pic/skills/shown/SKILL.md\\\\\", |" \
    -e 's|\\"content\\": \\"hi\\"}|\\"offset\\": 1}|' "$S/tool_use.sse" > "$T/read.sse"
grep -q 'skills/shown/SKILL.md' "$T/read.sse" || fail "read stream"
"$SERVER" "$T/port2" "$T/log2" 120 "sse:$T/read.sse" "sse:$S/text.sse" &
spid=$!
LOG="$T/log2"
i=0
while [ ! -s "$T/port2" ]; do i=$((i + 1)); [ "$i" -lt 600 ] || fail "second server"; sleep 0.05; done
printf '{"providers":{"fake":{"baseUrl":"http://127.0.0.1:%s","api":"anthropic-messages","apiKey":"$ANTHROPIC_API_KEY","models":[{"id":"m"}]}}}' \
    "$(cat "$T/port2")" > "$T/models.json"
pic ask 'load the skill' > "$T/out" 2> "$T/err" || fail "ask read: $(cat "$T/err")"
uses=$("$SQL" "$HOME/.pic/pic.sqlite" "SELECT uses FROM picu_skill_use WHERE name = 'shown' AND path LIKE '%/skills/shown/SKILL.md'")
[ "$uses" = 1 ] || fail "a read of a skill's file is not one use: '$uses' ($(cat "$T/err"))"
! grep -q 'budget' "$T/err" || fail "a warning with room to spare: $(cat "$T/err")"
printf 'PASS: a read of a skill'"'"'s SKILL.md counts as a use; no warning while the listing fits\n'

"$PIC" settings skillBudget 10 > /dev/null
pic ask 'over budget' > "$T/out" 2> "$T/err" || fail "ask over budget"
grep -q 'pic: the skill listing is over its budget of 10 characters (skillBudget): .* shown by name only (' "$T/err" \
    || fail "no budget warning in print mode: $(cat "$T/err")"
grep -q 'Every skill still loads with /skill:NAME' "$T/err" || fail "warning lacks the way to load"
pic --json ask 'over budget json' > "$T/out" 2> "$T/err" || fail "json ask over budget"
grep -q 'over its budget of 10 characters' "$T/err" || fail "no budget warning in JSON mode: $(cat "$T/err")"
! grep -q 'over its budget' "$T/out" || fail "the warning is in the JSON on stdout"
printf 'PASS: the budget warning goes to stderr in print and JSON modes\n'

"$PIC" settings skillBudget 0 > /dev/null
pic ask 'unlimited' > "$T/out" 2> "$T/err" || fail "ask unlimited"
! grep -q 'budget' "$T/err" || fail "a warning with no limit: $(cat "$T/err")"
printf 'PASS: a budget of 0 is no limit, and silent\n'

# enableSkillCommands=false disables /skill:name expansion while keeping <available_skills>.
"$PIC" settings --unset skillBudget > /dev/null
"$PIC" settings enableSkillCommands false > /dev/null
pic ask '/skill:alpha do not expand' > /dev/null 2>&1 || fail "ask with skill commands disabled"
n=$(ls "$LOG"/*.req | wc -l | tr -d ' ')
req="$LOG/$n.req"
grep -q '<available_skills>' "$req" || fail "enableSkillCommands false dropped available_skills"
grep -qF '/skill:alpha do not expand' "$req" || fail "enableSkillCommands false expanded /skill: $(cat "$req")"
! grep -qF 'Skill alpha step' "$req" || fail "enableSkillCommands false leaked skill body"
# pic chat with enableSkillCommands=false also sends /skill:... literally rather than unknown command.
printf '/skill:alpha chat literal\n' | pic chat > "$T/chat.out" 2> "$T/chat.err" || fail "chat with skill commands disabled"
! grep -q 'unknown command' "$T/chat.err" || fail "chat rejected /skill: as unknown command: $(cat "$T/chat.err")"
n=$(ls "$LOG"/*.req | wc -l | tr -d ' ')
req="$LOG/$n.req"
grep -qF '/skill:alpha chat literal' "$req" || fail "chat did not send literal /skill: $(cat "$req")"
! grep -qF 'Skill alpha step' "$req" || fail "chat leaked skill body when disabled"
"$PIC" settings --unset enableSkillCommands > /dev/null
printf 'PASS: enableSkillCommands=false disables /skill: expansion in ask and chat while keeping system prompt skills\n'

# defaultProjectTrust (ask|always|never) and explicit --approve / --no-approve flags.
TWS="$T/trust-ws"
mkdir -p "$TWS/.pic/skills/projonly"
cat > "$TWS/.pic/skills/projonly/SKILL.md" <<'EOF'
---
name: projonly
description: Only in trusted projects
---
secret project instruction
EOF
tpic() { "$PIC" --db "$T/tj.sqlite" --workspace "$TWS" --model fake/m "$@"; }
tpic ask 'trust default ask' > /dev/null 2>&1 || fail "trust default ask"
ln=$(ls "$LOG"/*.req | wc -l | tr -d ' ')
! grep -q 'projonly' "$LOG/$ln.req" || fail "ask mode loaded project skill"

"$PIC" settings defaultProjectTrust always > /dev/null
[ "$(tpic trust)" = undecided ] || fail "defaultProjectTrust=always changed pic trust output"
tpic ask 'trust default always' > /dev/null 2>&1 || fail "trust default always"
ln=$(ls "$LOG"/*.req | wc -l | tr -d ' ')
grep -q 'projonly' "$LOG/$ln.req" || fail "defaultProjectTrust=always did not load project skill"

tpic trust no > /dev/null
tpic ask 'explicit no overrides always' > /dev/null 2>&1 || fail "explicit no"
ln=$(ls "$LOG"/*.req | wc -l | tr -d ' ')
! grep -q 'projonly' "$LOG/$ln.req" || fail "explicit trust no overridden by defaultProjectTrust=always"

"$PIC" --db "$T/tj.sqlite" --workspace "$TWS" --model fake/m --approve ask 'cli approve wins' > /dev/null 2>&1 || fail "cli --approve"
ln=$(ls "$LOG"/*.req | wc -l | tr -d ' ')
grep -q 'projonly' "$LOG/$ln.req" || fail "--approve did not override trust no"

tpic trust yes > /dev/null
"$PIC" --db "$T/tj.sqlite" --workspace "$TWS" --model fake/m --no-approve ask 'cli no-approve wins' > /dev/null 2>&1 || fail "cli --no-approve"
ln=$(ls "$LOG"/*.req | wc -l | tr -d ' ')
! grep -q 'projonly' "$LOG/$ln.req" || fail "--no-approve did not override trust yes"

"$PIC" settings defaultProjectTrust never > /dev/null
"$PIC" settings --unset defaultProjectTrust > /dev/null
printf 'PASS: defaultProjectTrust and --approve / --no-approve follow precedence\n'
