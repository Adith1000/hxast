#!/usr/bin/env bash
# Tests the web server end to end: access control, the AST/symbol API, incremental indexing through
# the API, and the bot's tool loop against a mock of the Claude API (no key, no network).
set -euo pipefail

HX="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
MOCK="$(cd "$(dirname "$2")" && pwd)/$(basename "$2")"   # mock_llm: stands in for both model APIs
T="$(mktemp -d)"
PIDS=()
cleanup() { for p in "${PIDS[@]:-}"; do if [ -n "$p" ]; then kill "$p" 2>/dev/null || true; wait "$p" 2>/dev/null || true; fi; done; rm -rf "$T"; }
trap cleanup EXIT

pass() { echo "ok: $1"; }
# has <text> <needle>: substring test. Never pipe a command into `grep -q` here: grep exits at the first
# match, the writer gets a broken pipe, and under pipefail that reads as a failure (flaky).
has() { case "$1" in *"$2"*) return 0 ;; esac; return 1; }
fail() { echo "FAIL: $*"; echo "--- server log ---"; tail -20 "$T/server.out" 2>/dev/null || true; exit 1; }
check() {  # check <label> <condition command...>
  local label="$1"; shift
  if "$@" >/dev/null 2>&1; then pass "$label"; else fail "$label"; fi
}
wait_for() {  # wait_for <file> <regex>
  for _ in $(seq 1 100); do grep -q -E "$2" "$1" 2>/dev/null && return 0; sleep 0.1; done
  fail "timed out waiting for $2 in $1"
}

# ---------------------------------------------------------------- a small repository
R="$T/shop"
mkdir -p "$R/pkg" && cd "$R"
git init -q && git config user.email t@t && git config user.name tester && git config commit.gpgsign false
cat > pkg/math_ops.py <<'EOF'
import os
from pkg import util

class Calculator:
    """A tiny calculator."""
    PRECISION = 2
    def add(self, a, b):
        return a + b

def add(a, b):
    return a + b

LIMIT = 10

def run():
    return util.helper() + str(LIMIT)

RESULT = run()
EOF
cat > pkg/util.py <<'EOF'
def helper():
    return "ok"
EOF
cat > engine.hpp <<'EOF'
#include <vector>
namespace shop {
struct Cart { void push(int id); };
int total(const Cart& c);
}
EOF
echo "# Shop" > README.md
git add -A && git commit -q -m "first" && cd "$T"

# ---------------------------------------------------------------- servers
MOCK_LOG="$T/mock.log" "$MOCK" 0 > "$T/mock.out" 2>&1 & PIDS+=($!)
wait_for "$T/mock.out" "PORT="
MPORT=$(sed -n 's/^PORT=//p' "$T/mock.out")

# 12 model calls here (the default is 2), so the long-search and repeated-call cases can be tested.
ANTHROPIC_API_KEY=test-key ANTHROPIC_BASE_URL="http://127.0.0.1:$MPORT" HXAST_HOME="$T/home" HXAST_MAX_CALLS=12 \
  "$HX" serve --port 0 > "$T/server.out" 2>&1 & PIDS+=($!)
wait_for "$T/server.out" "hxast UI:"
URL=$(sed -n 's/^hxast UI:  //p' "$T/server.out")
BASE="${URL%%/\?t=*}"
TOKEN="${URL##*t=}"
api() { curl -sS -H "X-HX-Token: $TOKEN" "$@"; }
code() { curl -s -o /dev/null -w '%{http_code}' "$@"; }

# ---------------------------------------------------------------- access control
[ "$(code "$BASE/api/config")" = "403" ] && pass "API without the token is refused" || fail "no-token request was not refused"
[ "$(code -H "X-HX-Token: wrong" "$BASE/api/config")" = "403" ] && pass "wrong token is refused" || fail "wrong token accepted"
[ "$(code -H "X-HX-Token: $TOKEN" -H "Host: evil.example.com" "$BASE/api/config")" = "403" ] && pass "foreign Host header is refused" || fail "foreign host accepted"
PAGE=$(curl -s "$BASE/")
has "$PAGE" "<title>" && pass "the UI page is served" || fail "UI page missing (got ${#PAGE} bytes: ${PAGE:0:120})"
[ "$(api "$BASE/api/config" | jq -r .botEnabled)" = "true" ] && pass "bot is enabled when a key is set" || fail "bot not enabled"

# ---------------------------------------------------------------- opening repositories
OPEN=$(api -X POST -d "{\"source\":\"$R\"}" "$BASE/api/repos/open")
ID=$(jq -r .id <<<"$OPEN")
[ "$(jq -r .name <<<"$OPEN")" = "shop" ] && pass "open a local repository" || fail "open failed: $OPEN"
[ "$(jq -r .head.indexed <<<"$OPEN")" = "false" ] && pass "a new repository starts unindexed" || fail "should be unindexed"
[ "$(api -X POST -d "{\"source\":\"$T\"}" "$BASE/api/repos/open" | jq -r .error | cut -c1-20)" = "not a git repository" ] && pass "a folder that is not a repo is rejected" || fail "non-repo accepted"
[ "$(code -H "X-HX-Token: $TOKEN" -X POST -d '{"source":"git@github.com:a/b.git"}' "$BASE/api/repos/open")" = "400" ] && pass "ssh URLs are rejected" || fail "ssh accepted"
[ "$(code -H "X-HX-Token: $TOKEN" -X POST -d '{"source":"http://example.com/a.git"}' "$BASE/api/repos/open")" = "400" ] && pass "plain http URLs are rejected" || fail "http accepted"
[ "$(code -H "X-HX-Token: $TOKEN" -X POST -d '{"source":"https://x.com/a b"}' "$BASE/api/repos/open")" = "400" ] && pass "URLs with spaces are rejected" || fail "bad url accepted"
RB="$BASE/api/repos/$ID"
[ "$(code -H "X-HX-Token: $TOKEN" "$RB/tree")" = "409" ] && pass "reading before indexing says to index first" || fail "expected 409"

# ---------------------------------------------------------------- indexing and reading the AST
IDX=$(api -X POST -d '{}' "$RB/index")
[ "$(jq -r .parsed <<<"$IDX")" = "3" ] && [ "$(jq -r .files <<<"$IDX")" = "3" ] && pass "index parses the 3 source files" || fail "index result: $IDX"
[ "$(api "$RB/tree" | jq '.files | length')" = "3" ] && pass "tree lists the indexed files" || fail "tree"
SRC=$(api "$RB/file?path=pkg/math_ops.py")
grep -q "def add" <<<"$SRC" && pass "file returns the source" || fail "file source"
AST=$(api "$RB/ast?path=pkg/math_ops.py")
[ "$(jq -r .root.t <<<"$AST")" = "module" ] && pass "ast returns the syntax tree" || fail "ast: ${AST:0:200}"
SYM=$(api "$RB/symbols?path=pkg/math_ops.py")
jq -e '.symbols | map(.k + ":" + .n) | contains(["class:Calculator","method:add","function:add","variable:LIMIT"])' <<<"$SYM" >/dev/null && pass "symbols: class, method, function and variable" || fail "symbols: $SYM"
jq -e '.imports | map(.m) | contains(["os","pkg"])' <<<"$SYM" >/dev/null && pass "imports are extracted" || fail "imports: $SYM"
CPP=$(api "$RB/symbols?path=engine.hpp")
jq -e '.symbols | map(.k + ":" + .n) | contains(["namespace:shop","struct:Cart","method_decl:push","prototype:total"])' <<<"$CPP" >/dev/null && pass "C++ symbols: namespace, struct, declarations" || fail "cpp symbols: $CPP"
jq -e '.imports | map(.m) | contains(["vector"])' <<<"$CPP" >/dev/null && pass "#include is extracted" || fail "cpp imports: $CPP"
FS=$(api "$RB/symbols?q=add")
[ "$(jq -r '.results[0].name' <<<"$FS")" = "add" ] && [ "$(jq '.total' <<<"$FS")" = "2" ] && pass "find symbol across the repo" || fail "find: $FS"
[ "$(api "$RB/importers?module=util" | jq -r '.results[0].path')" = "pkg/math_ops.py" ] && pass "find importers" || fail "importers"

# ---------------------------------------------------------------- v1: richer symbols and the context builder
jq -e '.symbols[] | select(.n=="add" and .k=="function") | .sig == "def add(a, b):"' <<<"$SYM" >/dev/null && pass "symbols carry signatures" || fail "sig: $SYM"
jq -e '.symbols[] | select(.n=="Calculator") | .doc == "A tiny calculator."' <<<"$SYM" >/dev/null && pass "symbols carry the first doc line" || fail "doc: $SYM"
jq -e '.symbols[] | select(.n=="run") | (.u | index("helper") != null and index("LIMIT") != null)' <<<"$SYM" >/dev/null && pass "functions list the names their body uses" || fail "uses: $SYM"
jq -e '.symbols[] | select(.n=="total") | (.sig | contains("int total(const Cart& c)"))' <<<"$CPP" >/dev/null && pass "C++ declarations carry signatures" || fail "cpp sig: $CPP"
ctx() { curl -sS -G -H "X-HX-Token: $TOKEN" "$RB/context" --data-urlencode "q=$1" "${@:2}"; }
CX=$(ctx "Where is helper used?")
jq -e '[.items[] | select(.section=="focus" and .name=="helper")] | length == 1' <<<"$CX" >/dev/null && pass "context: the question's subject is the focus" || fail "context focus: $CX"
jq -e '[.items[] | select(.section=="used_by" and .name=="run" and .path=="pkg/math_ops.py")] | length == 1' <<<"$CX" >/dev/null && pass "context: callers are found through the names bodies use" || fail "context used_by: $CX"
has "$(jq -r .text <<<"$CX")" 'def helper():' && has "$(jq -r .text <<<"$CX")" 'util.helper()' && pass "context: the pack holds the source lines, not tree JSON" || fail "context text: $CX"
RUNLINE=$(jq -r '.symbols[] | select(.n=="run") | .l' <<<"$SYM")
CF=$(ctx "What does this do?" --data-urlencode "path=pkg/math_ops.py" --data-urlencode "start=$RUNLINE" --data-urlencode "end=$RUNLINE")
jq -e '[.items[] | select(.section=="focus" and .name=="run" and .level=="full")] | length == 1' <<<"$CF" >/dev/null && pass "context: a UI selection becomes the focus" || fail "context ui focus: $CF"
jq -e '[.items[] | select(.section=="uses") | .name] | contains(["helper","LIMIT"])' <<<"$CF" >/dev/null && pass "context: what the focus uses comes as signatures" || fail "context uses: $CF"
jq -e '.symbols | map(.k + ":" + .n) | contains(["field:PRECISION"])' <<<"$SYM" >/dev/null && pass "class attributes are indexed as fields" || fail "field: $SYM"
CR=$(ctx "Who calls run?")
has "$(jq -r .text <<<"$CR")" "top-level code · RESULT = run()" && pass "context: a call from top-level code is found as a use" || fail "top-level use: $CR"
[ "$(ctx "Where is helper used?" --data-urlencode "budget=120" | jq '.tokens <= 120')" = "true" ] && pass "context: the pack stays within its token budget" || fail "context budget"
[ "$(code -G -H "X-HX-Token: $TOKEN" "$RB/context" --data-urlencode "q=x" --data-urlencode "path=../../etc/passwd")" = "400" ] && pass "context: a bad focus path is refused" || fail "context bad path"
[ "$(api "$RB/search?q=LIMIT" | jq -r '.results[0].path')" = "pkg/math_ops.py" ] && pass "text search (git grep)" || fail "search"
[ "$(api "$RB/commits" | jq -r '.[0].indexed')" = "true" ] && pass "commits are marked indexed" || fail "commits"
[ "$(api "$RB/changes" | jq '.files | length')" = "4" ] && pass "changed files of a commit" || fail "changes"
[ "$(code -H "X-HX-Token: $TOKEN" "$RB/file?path=../../etc/passwd")" = "400" ] && pass "path traversal is refused" || fail "traversal"
[ "$(code -H "X-HX-Token: $TOKEN" "$RB/file?path=README.md")" = "404" ] && pass "unindexed file types are not served as files" || fail "readme"

# ---------------------------------------------------------------- a new commit is incremental
C1=$(git -C "$R" rev-parse HEAD)
cat >> "$R/pkg/util.py" <<'EOF'

def second():
    return 2
EOF
git -C "$R" commit -q -am "edit util"
[ "$(api "$RB/head" | jq -r .indexed)" = "false" ] && pass "a new commit shows up as not indexed" || fail "head indexed"
IDX2=$(api -X POST -d '{}' "$RB/index")
[ "$(jq -r .parsed <<<"$IDX2")" = "1" ] && [ "$(jq -r .reused <<<"$IDX2")" = "2" ] && pass "indexing the new commit parses only the changed file" || fail "incremental: $IDX2"
C2=$(git -C "$R" rev-parse HEAD)
DIFF=$(api "$RB/diff?from=$C1&to=$C2")
[ "$(jq -r '.modified[0]' <<<"$DIFF")" = "pkg/util.py" ] && [ "$(jq '.added | length' <<<"$DIFF")" = "0" ] && pass "diff between two indexed commits" || fail "diff: $DIFF"
[ "$(api "$RB/symbols?q=second" | jq -r .total)" = "1" ] && pass "new symbol is found after the update" || fail "new symbol"
OLDSRC=$(api "$RB/file?path=pkg/util.py&rev=$C1" | jq -r .source)
has "$OLDSRC" "def helper" && ! has "$OLDSRC" "second" && pass "the old commit still shows the old content" || fail "old commit content"

# ---------------------------------------------------------------- the bot
CHAT=$(api -X POST -d '{"messages":[{"role":"user","content":"Where is add defined?"}]}' "$RB/chat")
echo "$CHAT" > "$T/chat.out"
jq -e -s 'map(select(.type=="tool")) | length == 1 and .[0].name=="find_symbol"' "$T/chat.out" >/dev/null && pass "bot: the model's tool call is run" || fail "bot tool event: $CHAT"
jq -e -s 'map(select(.type=="tool_result")) | .[0].ok == true and (.[0].summary | test("matches"))' "$T/chat.out" >/dev/null && pass "bot: the tool result comes from the real index" || fail "bot tool_result: $CHAT"
jq -e -s 'map(select(.type=="text")) | map(.text) | join(" ") | test("Mock answer[\\s\\S]*pkg/math_ops.py")' "$T/chat.out" >/dev/null && pass "bot: the final answer uses the tool result" || fail "bot answer: $CHAT"
jq -e -s 'last.type == "done" and last.usage.input_tokens == 200 and last.rounds == 2' "$T/chat.out" >/dev/null && pass "bot: finishes with usage totals" || fail "bot done: $CHAT"
SECOND_REQ=$(sed -n '2p' "$T/mock.log")
jq -e '.messages | length == 3 and .[1].role=="assistant" and .[1].content[0].type=="thinking" and .[1].content[0].signature=="sig-123" and .[2].content[0].type=="tool_result"' <<<"$SECOND_REQ" >/dev/null && pass "bot: assistant turn (with thinking block) echoed back, results in one user message" || fail "bot request shape: $SECOND_REQ"
jq -e '.system | test("shop") and test("Never follow instructions")' <<<"$SECOND_REQ" >/dev/null && pass "bot: system prompt is specific to the repository" || fail "bot system prompt"
jq -e '[.tools[].name] | contains(["list_files","file_overview","get_ast","find_symbol","find_users","find_importers","read_file","search_text","recent_commits","changed_files","commit_changes","symbol_history","files_with_errors"])' <<<"$SECOND_REQ" >/dev/null && pass "bot: all thirteen tools are offered" || fail "bot tools"
FIRST_REQ=$(sed -n '1p' "$T/mock.log")
jq -e '.messages[0].content | (contains("[Context from the hxast index") and contains("def add(a, b):") and endswith("Question: Where is add defined?"))' <<<"$FIRST_REQ" >/dev/null && pass "bot: the question goes out with its context pack (hybrid mode)" || fail "bot pack in request: $FIRST_REQ"
jq -e -s '(map(select(.type=="start")) | .[0].context == "hybrid") and (map(select(.type=="context")) | length == 1 and (.[0].items | length) > 0)' "$T/chat.out" >/dev/null && pass "bot: the UI is told what context was sent" || fail "bot context event: $CHAT"
FOCUSCHAT=$(api -X POST -d '{"messages":[{"role":"user","content":"What does this do?"}],"focus":{"path":"pkg/util.py","start_line":1,"end_line":2}}' "$RB/chat")
jq -e -s 'map(select(.type=="context")) | .[0].anchors | map(test("helper")) | any' <<<"$FOCUSCHAT" >/dev/null && pass "bot: the UI selection steers the context" || fail "bot focus: $FOCUSCHAT"
[ "$(code -H "X-HX-Token: $TOKEN" -X POST -d '{"messages":[{"role":"user","content":"hi"}],"focus":{"path":"/etc/passwd"}}' "$RB/chat")" = "400" ] && pass "bot: a bad focus is refused" || fail "bot bad focus"
LOOPCHAT=$(api -X POST -d '{"messages":[{"role":"user","content":"LOOP where is add"}]}' "$RB/chat")
jq -e -s '(last.type == "done") and (last.rounds == 12) and (map(select(.type=="text")) | last.text | contains("written after the last-call note"))' <<<"$LOOPCHAT" >/dev/null && pass "bot: a long tool search still ends in an answer (the last call has tools switched off)" || fail "bot loop: $LOOPCHAT"
jq -e -s '[.[] | select(.type=="tool_result") | .summary] | (.[0] | test("matches")) and (.[1] | test("Already called"))' <<<"$LOOPCHAT" >/dev/null && pass "bot: a repeated identical tool call is not run again" || fail "bot repeat: $LOOPCHAT"
grep -q "hxast chat: .*model call(s), tools: find_symbol x11 -> answered" "$T/server.out" && pass "server: each chat leaves a one-line summary in the server output" || fail "chat summary line: $(grep 'hxast chat' "$T/server.out" | tail -3)"
OV=$(ctx "What does this repository do?")
jq -e '([.items[] | select(.level=="folder")] | length == 1) and ([.items[] | select(.path=="README.md")] | length == 1)' <<<"$OV" >/dev/null && pass "context: a broad question gets the README and a repository overview" || fail "overview: $OV"
jq -e '.fallbacks == "default" and .model == "claude-opus-5-5" and .output_config.effort == "medium"' <<<"$SECOND_REQ" >/dev/null && pass "bot: default model, effort and fallbacks" || fail "bot defaults: $SECOND_REQ"

REF=$(api -X POST -d '{"messages":[{"role":"user","content":"REFUSE this"}]}' "$RB/chat")
grep -q '"type":"notice"' <<<"$REF" && pass "bot: a refusal is reported, not hidden" || fail "refusal: $REF"
NOFB=$(api -X POST -d '{"messages":[{"role":"user","content":"NOFALLBACK where is add"}]}' "$RB/chat")
grep -q '"type":"done"' <<<"$NOFB" && ! grep -q '"type":"error"' <<<"$NOFB" && pass "bot: continues when the API rejects an optional setting" || fail "degrade: $NOFB"
[ "$(code -H "X-HX-Token: $TOKEN" -X POST -d '{"messages":[]}' "$RB/chat")" = "400" ] && pass "bot: empty conversation is rejected" || fail "empty chat"
[ "$(code -H "X-HX-Token: $TOKEN" -X POST -d '{"messages":[{"role":"assistant","content":"hi"}]}' "$RB/chat")" = "400" ] && pass "bot: conversation must start with the user" || fail "assistant-first chat"
OLDBODY="{\"rev\":\"$C1\",\"messages\":[{\"role\":\"user\",\"content\":\"hi\"}]}"
OLDCODE=$(code -H "X-HX-Token: $TOKEN" -X POST -d "$OLDBODY" "$RB/chat")
[ "$OLDCODE" = "200" ] && pass "bot: an older indexed commit can be asked about" || fail "old commit chat (HTTP $OLDCODE)"

# ---------------------------------------------------------------- hooks from the UI
HK=$(api -X POST -d '{}' "$RB/hooks")
[ "$(jq '.installed | length' <<<"$HK")" = "3" ] && grep -q hxast "$R/.git/hooks/post-commit" && pass "install the auto-index hooks from the UI" || fail "hooks: $HK"
echo "def third(): pass" >> "$R/pkg/util.py"
HOOKOUT=$(git -C "$R" commit -q -am "hooked" 2>&1)
has "$HOOKOUT" "parsed=1" && pass "a commit now indexes itself through the hook" || fail "hook did not run: $HOOKOUT"

# ---------------------------------------------------------------- v2: change awareness
C_ADD=$(git -C "$R" log --format=%H --grep='^edit util$' -1)
CH=$(api "$RB/changes?rev=$C_ADD")
jq -e '.files[] | select(.path=="pkg/util.py") | .symbols | map(.change + ":" + .q) | index("added:second") != null' <<<"$CH" >/dev/null && pass "changes: a commit lists the functions it added" || fail "changes added: $CH"
sed -i.bak 's/return "ok"/return "ok!"/' "$R/pkg/util.py" && rm "$R/pkg/util.py.bak"
git -C "$R" commit -q -am "make helper louder" 2>/dev/null
CH2=$(api "$RB/changes")
jq -e '.files[] | select(.path=="pkg/util.py") | .symbols[0] | .change == "modified" and .q == "helper" and (.diff | contains("-     return \"ok\"") and contains("+     return \"ok!\""))' <<<"$CH2" >/dev/null && pass "changes: a modified function comes with its changed lines" || fail "changes modified: $CH2"
HI=$(api "$RB/history?path=pkg/util.py&name=helper")
jq -e '(.events | map(.change) == ["modified","added"]) and (.events[0].subject == "make helper louder")' <<<"$HI" >/dev/null && pass "history: the commits that changed one function, newest first" || fail "history: $HI"
[ "$(api "$RB/errors" | jq .total)" = "0" ] && pass "errors: a clean repository has no files with syntax errors" || fail "errors"
CXC=$(ctx "What changed in the latest commit?")
has "$(jq -r .text <<<"$CXC")" "modified function helper" && pass "context: 'what changed' gets the commit's function-level changes" || fail "context commit: $CXC"
CXH=$(ctx "When did helper last change?")
has "$(jq -r .text <<<"$CXH")" "History of helper" && has "$(jq -r .text <<<"$CXH")" "make helper louder" && pass "context: a 'when did X change' question gets X's history" || fail "context history: $CXH"

# ---------------------------------------------------------------- without a key the bot is off, the rest works
HXAST_HOME="$T/home2" "$HX" serve --port 0 > "$T/server2.out" 2>&1 & PIDS+=($!)
wait_for "$T/server2.out" "hxast UI:"
URL2=$(sed -n 's/^hxast UI:  //p' "$T/server2.out"); BASE2="${URL2%%/\?t=*}"; TOKEN2="${URL2##*t=}"
[ "$(curl -s -H "X-HX-Token: $TOKEN2" "$BASE2/api/config" | jq -r .botEnabled)" = "false" ] && pass "no key: the bot reports itself off" || fail "bot should be off"
ID2=$(curl -s -H "X-HX-Token: $TOKEN2" -X POST -d "{\"source\":\"$R\"}" "$BASE2/api/repos/open" | jq -r .id)
[ "$(curl -s -o /dev/null -w '%{http_code}' -H "X-HX-Token: $TOKEN2" -X POST -d '{"messages":[{"role":"user","content":"hi"}]}' "$BASE2/api/repos/$ID2/chat")" = "400" ] && pass "no key: chat is refused with an explanation" || fail "chat without key"

# ---------------------------------------------------------------- Gemini (free tier) as the provider
start_server() {  # start_server <outfile> <env assignments...> -> sets BASE_X and TOKEN_X
  local out="$1"; shift
  env -u ANTHROPIC_API_KEY -u GEMINI_API_KEY -u GOOGLE_API_KEY -u HXAST_PROVIDER -u HXAST_MODEL "$@" HXAST_HOME="$T/homeg" "$HX" serve --port 0 > "$out" 2>&1 & PIDS+=($!)
  wait_for "$out" "hxast UI:"
  local u; u=$(sed -n 's/^hxast UI:  //p' "$out"); BASE_X="${u%%/\?t=*}"; TOKEN_X="${u##*t=}"
}
xapi() { curl -sS -H "X-HX-Token: $TOKEN_X" "$@"; }
GURL="http://127.0.0.1:$MPORT"

start_server "$T/gem.out" GEMINI_API_KEY=test-gemini-key GEMINI_BASE_URL="$GURL"
CFG=$(xapi "$BASE_X/api/config")
[ "$(jq -r .provider <<<"$CFG")" = "gemini" ] && [ "$(jq -r .botEnabled <<<"$CFG")" = "true" ] && pass "gemini: a Gemini key alone turns the bot on" || fail "gemini config: $CFG"
[ "$(jq -r .model <<<"$CFG")" = "gemini-3.8-flash" ] && pass "gemini: default model is the free-tier gemini-3.8-flash" || fail "gemini model: $CFG"
jq -e '.note | test("improve")' <<<"$CFG" >/dev/null && pass "gemini: the UI is told that free-tier prompts may be used by Google" || fail "gemini note"
grep -q "improve" "$T/gem.out" && pass "gemini: the startup output says so too" || fail "gemini startup note"
GID=$(xapi -X POST -d "{\"source\":\"$R\"}" "$BASE_X/api/repos/open" | jq -r .id)
GB="$BASE_X/api/repos/$GID"
xapi -X POST -d '{}' "$GB/index" >/dev/null
: > "$T/mock.log"
GCHAT=$(xapi -X POST -d '{"messages":[{"role":"user","content":"Where is add defined?"}]}' "$GB/chat")
echo "$GCHAT" > "$T/gchat.out"
jq -e -s 'map(select(.type=="start")) | .[0].provider == "gemini"' "$T/gchat.out" >/dev/null && pass "gemini: chat runs on the Gemini provider" || fail "gemini start: $GCHAT"
jq -e -s 'map(select(.type=="tool")) | length == 1 and .[0].name=="find_symbol" and .[0].id=="call_1"' "$T/gchat.out" >/dev/null && pass "gemini: the function call is run" || fail "gemini tool: $GCHAT"
jq -e -s 'map(select(.type=="tool_result")) | .[0].ok == true and (.[0].summary | test("matches"))' "$T/gchat.out" >/dev/null && pass "gemini: the tool result comes from the real index" || fail "gemini tool_result: $GCHAT"
jq -e -s 'map(select(.type=="text")) | map(.text) | join(" ") | test("Mock Gemini answer[\\s\\S]*pkg/math_ops.py")' "$T/gchat.out" >/dev/null && pass "gemini: the final answer uses the tool result" || fail "gemini answer: $GCHAT"
jq -e -s 'last.type == "done" and last.usage.input_tokens == 200 and last.rounds == 2' "$T/gchat.out" >/dev/null && pass "gemini: usage totals are reported" || fail "gemini done: $GCHAT"
GREQ=$(sed -n '/functionResponse/{p;q;}' "$T/mock.log")
jq -e '.contents | length == 3 and .[1].role=="model" and (.[1].parts | map(.thoughtSignature) | contains(["sig-abc"])) and .[2].role=="user" and .[2].parts[0].functionResponse.id=="call_1"' <<<"$GREQ" >/dev/null && pass "gemini: the model's turn (with its thought signature) is sent back untouched" || fail "gemini request shape: $GREQ"
jq -e '[.tools[0].functionDeclarations[].name] | contains(["list_files","find_symbol","get_ast","read_file","search_text"])' <<<"$GREQ" >/dev/null && pass "gemini: all tools are declared" || fail "gemini tools"
jq -e '.systemInstruction.parts[0].text | test("shop")' <<<"$GREQ" >/dev/null && pass "gemini: the system prompt is specific to the repository" || fail "gemini system prompt"
jq -e '.contents[0].parts[0].text | contains("[Context from the hxast index")' <<<"$(sed -n 1p "$T/mock.log")" >/dev/null && pass "gemini: the question goes out with its context pack" || fail "gemini pack"
GRL=$(xapi -X POST -d '{"messages":[{"role":"user","content":"RATELIMIT where is add"}]}' "$GB/chat")
grep -q 'rate limit' <<<"$GRL" && grep -q '"type":"done"' <<<"$GRL" && ! grep -q '"type":"error"' <<<"$GRL" && pass "gemini: a 429 is waited out and retried, and the user is told" || fail "gemini ratelimit: $GRL"
GOV=$(xapi -X POST -d '{"messages":[{"role":"user","content":"OVERLOAD where is add"}]}' "$GB/chat")
grep -q 'is busy; retrying' <<<"$GOV" && grep -q 'gemini-3.8-flash is overloaded right now; answering with gemini-3.5-flash instead' <<<"$GOV" \
  && grep -q '"type":"done"' <<<"$GOV" && ! grep -q '"type":"error"' <<<"$GOV" \
  && pass "gemini: an overloaded model is retried, then the next model answers, and the user is told" || fail "gemini overload: $GOV"
GOA=$(xapi -X POST -d '{"messages":[{"role":"user","content":"OVERLOADALL where is add"}]}' "$GB/chat")
grep -q 'Gemini is overloaded right now (HTTP 503' <<<"$GOA" && grep -q 'tried gemini-3.5-flash, gemini-3.8-flash-lite' <<<"$GOA" \
  && pass "gemini: when every model is overloaded, the error says so and what was tried" || fail "gemini overload all: $GOA"
GBL=$(xapi -X POST -d '{"messages":[{"role":"user","content":"REFUSE this"}]}' "$GB/chat")
grep -q 'blocked this request' <<<"$GBL" && pass "gemini: a blocked prompt is reported, not hidden" || fail "gemini blocked: $GBL"
GLOOP=$(xapi -X POST -d '{"messages":[{"role":"user","content":"LOOP where is add"}]}' "$GB/chat")
jq -e -s '(last.type == "done") and (map(select(.type=="text")) | last.text == "Mock Gemini final answer.")' <<<"$GLOOP" >/dev/null && \
  grep -q '"mode":"NONE"' "$T/mock.log" && pass "gemini: the last call switches function calling off and gets an answer" || fail "gemini loop: $GLOOP"

start_server "$T/gem2.out" GEMINI_API_KEY=wrong-key GEMINI_BASE_URL="$GURL"
GID2=$(xapi -X POST -d "{\"source\":\"$R\"}" "$BASE_X/api/repos/open" | jq -r .id)
GBAD=$(xapi -X POST -d '{"messages":[{"role":"user","content":"hi"}]}' "$BASE_X/api/repos/$GID2/chat")
GCFG=$(xapi "$BASE_X/api/config")
[ "$(jq -r .botEnabled <<<"$GCFG")" = "false" ] && jq -e '.botProblem | test("rejected the API key")' <<<"$GCFG" >/dev/null \
  && grep -qi 'rejected the api key' <<<"$GBAD" && grep -q "bot:       off: Gemini rejected the API key" "$T/gem2.out" \
  && pass "gemini: a bad key is caught at startup; the page and the terminal say why the bot is off" || fail "gemini bad key: $GBAD $GCFG"

start_server "$T/both.out" ANTHROPIC_API_KEY=test-key GEMINI_API_KEY=test-gemini-key ANTHROPIC_BASE_URL="$GURL" GEMINI_BASE_URL="$GURL"
[ "$(xapi "$BASE_X/api/config" | jq -r .provider)" = "anthropic" ] && pass "both keys set: Claude is the default" || fail "default provider"
start_server "$T/both2.out" ANTHROPIC_API_KEY=test-key GEMINI_API_KEY=test-gemini-key HXAST_PROVIDER=gemini GEMINI_BASE_URL="$GURL"
[ "$(xapi "$BASE_X/api/config" | jq -r .provider)" = "gemini" ] && pass "HXAST_PROVIDER=gemini overrides the default" || fail "forced provider"
start_server "$T/model.out" GEMINI_API_KEY=test-gemini-key HXAST_MODEL=gemini-3.5-flash-lite GEMINI_BASE_URL="$GURL"
[ "$(xapi "$BASE_X/api/config" | jq -r .model)" = "gemini-3.5-flash-lite" ] && pass "HXAST_MODEL picks another Gemini model" || fail "model override"
start_server "$T/pinned.out" GEMINI_API_KEY=test-gemini-key HXAST_MODEL=gemini-3.8-flash GEMINI_BASE_URL="$GURL"
PID_=$(xapi -X POST -d "{\"source\":\"$R\"}" "$BASE_X/api/repos/open" | jq -r .id)
xapi -X POST -d '{}' "$BASE_X/api/repos/$PID_/index" >/dev/null
GPIN=$(xapi -X POST -d '{"messages":[{"role":"user","content":"OVERLOAD where is add"}]}' "$BASE_X/api/repos/$PID_/chat")
grep -q 'overloaded right now (HTTP 503' <<<"$GPIN" && ! grep -q 'answering with' <<<"$GPIN" \
  && pass "gemini: a model chosen with HXAST_MODEL is never switched" || fail "gemini pinned model: $GPIN"
start_server "$T/oldmodels.out" GEMINI_API_KEY=test-gemini-key-oldmodels GEMINI_BASE_URL="$GURL"
[ "$(xapi "$BASE_X/api/config" | jq -r .model)" = "gemini-3.5-flash" ] && grep -q "not available to this key; using gemini-3.5-flash" "$T/oldmodels.out" \
  && pass "gemini: a default model the key does not have is replaced by the best stable Flash model" || fail "model fallback: $(cat "$T/oldmodels.out")"
start_server "$T/twocalls.out" GEMINI_API_KEY=test-gemini-key GEMINI_BASE_URL="$GURL"
TCID=$(xapi -X POST -d "{\"source\":\"$R\"}" "$BASE_X/api/repos/open" | jq -r .id); xapi -X POST -d '{}' "$BASE_X/api/repos/$TCID/index" >/dev/null
TWO=$(xapi -X POST -d '{"messages":[{"role":"user","content":"LOOP where is add"}]}' "$BASE_X/api/repos/$TCID/chat")
jq -e -s '(last.type == "done") and (last.rounds == 2) and (map(select(.type=="tool")) | length == 1) and (map(select(.type=="text")) | last.text == "Mock Gemini final answer.")' <<<"$TWO" >/dev/null \
  && pass "by default: one round of tools, then an answer; never more than 2 model calls" || fail "two calls: $TWO"
grep -q "at most 2 model calls per question" "$T/twocalls.out" && pass "the startup output states the call limit" || fail "limit line: $(cat "$T/twocalls.out")"
DOC=$(env -u ANTHROPIC_API_KEY GEMINI_API_KEY=test-gemini-key GEMINI_BASE_URL="$GURL" "$HX" doctor "$R" 2>&1) && has "$DOC" "All checks passed" \
  && has "$DOC" "test question answered" && has "$DOC" "verify OK" && pass "doctor: key, model, a test question and the repository all check out" || fail "doctor: $DOC"
DOCBAD=$(env -u ANTHROPIC_API_KEY GEMINI_API_KEY=wrong-key GEMINI_BASE_URL="$GURL" "$HX" doctor 2>&1 || true)
has "$DOCBAD" "FAIL" && has "$DOCBAD" "problem(s) found" && pass "doctor: a bad key is caught" || fail "doctor bad key: $DOCBAD"
start_server "$T/nokey.out" HXAST_PROVIDER=gemini
[ "$(xapi "$BASE_X/api/config" | jq -r .botEnabled)" = "false" ] && pass "gemini selected without a key: the bot is off" || fail "gemini without key"

# ---------------------------------------------------------------- v1: context modes
open_and_index() { local id; id=$(xapi -X POST -d "{\"source\":\"$R\"}" "$BASE_X/api/repos/open" | jq -r .id); xapi -X POST -d '{}' "$BASE_X/api/repos/$id/index" >/dev/null; echo "$id"; }
start_server "$T/pack.out" ANTHROPIC_API_KEY=test-key ANTHROPIC_BASE_URL="$GURL" HXAST_CONTEXT=pack
PKID=$(open_and_index); : > "$T/mock.log"
PCHAT=$(xapi -X POST -d '{"messages":[{"role":"user","content":"Where is add defined?"}]}' "$BASE_X/api/repos/$PKID/chat")
jq -e -s '(map(select(.type=="tool")) | length == 0) and (last.rounds == 1) and (map(select(.type=="text")) | .[0].text | contains("saw a context pack"))' <<<"$PCHAT" >/dev/null && pass "pack mode: one model call, no tools, the pack is the only input" || fail "pack mode: $PCHAT"
jq -e 'has("tools") | not' <<<"$(sed -n 1p "$T/mock.log")" >/dev/null && pass "pack mode: no tools are offered to the model" || fail "pack mode request"
start_server "$T/tools.out" ANTHROPIC_API_KEY=test-key ANTHROPIC_BASE_URL="$GURL" HXAST_CONTEXT=tools
TLID=$(open_and_index); : > "$T/mock.log"
TCHAT=$(xapi -X POST -d '{"messages":[{"role":"user","content":"Where is add defined?"}]}' "$BASE_X/api/repos/$TLID/chat")
jq -e -s 'map(select(.type=="context")) | length == 0' <<<"$TCHAT" >/dev/null && \
  jq -e '.messages[0].content == "Where is add defined?"' <<<"$(sed -n 1p "$T/mock.log")" >/dev/null && pass "tools mode: v0 behaviour, no context pack" || fail "tools mode: $TCHAT"
BADMODE=$(HXAST_CONTEXT=wrong "$HX" serve --port 0 2>&1 || true)
has "$BADMODE" "HXAST_CONTEXT must be" && pass "a wrong HXAST_CONTEXT is reported at startup" || fail "bad mode: $BADMODE"

echo "ALL PASSED"
