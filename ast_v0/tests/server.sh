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
    def add(self, a, b):
        return a + b

def add(a, b):
    return a + b

LIMIT = 10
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

ANTHROPIC_API_KEY=test-key ANTHROPIC_BASE_URL="http://127.0.0.1:$MPORT" HXAST_HOME="$T/home" \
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
jq -e '[.tools[].name] | contains(["list_files","file_overview","get_ast","find_symbol","find_importers","read_file","search_text","recent_commits","changed_files"])' <<<"$SECOND_REQ" >/dev/null && pass "bot: all nine tools are offered" || fail "bot tools"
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
GRL=$(xapi -X POST -d '{"messages":[{"role":"user","content":"RATELIMIT where is add"}]}' "$GB/chat")
grep -q 'rate limit' <<<"$GRL" && grep -q '"type":"done"' <<<"$GRL" && ! grep -q '"type":"error"' <<<"$GRL" && pass "gemini: a 429 is waited out and retried, and the user is told" || fail "gemini ratelimit: $GRL"
GBL=$(xapi -X POST -d '{"messages":[{"role":"user","content":"REFUSE this"}]}' "$GB/chat")
grep -q 'blocked this request' <<<"$GBL" && pass "gemini: a blocked prompt is reported, not hidden" || fail "gemini blocked: $GBL"

start_server "$T/gem2.out" GEMINI_API_KEY=wrong-key GEMINI_BASE_URL="$GURL"
GID2=$(xapi -X POST -d "{\"source\":\"$R\"}" "$BASE_X/api/repos/open" | jq -r .id)
GBAD=$(xapi -X POST -d '{"messages":[{"role":"user","content":"hi"}]}' "$BASE_X/api/repos/$GID2/chat")
grep -q '"type":"error"' <<<"$GBAD" && grep -qi 'api key' <<<"$GBAD" && pass "gemini: a bad key is reported clearly" || fail "gemini bad key: $GBAD"

start_server "$T/both.out" ANTHROPIC_API_KEY=test-key GEMINI_API_KEY=test-gemini-key ANTHROPIC_BASE_URL="$GURL" GEMINI_BASE_URL="$GURL"
[ "$(xapi "$BASE_X/api/config" | jq -r .provider)" = "anthropic" ] && pass "both keys set: Claude is the default" || fail "default provider"
start_server "$T/both2.out" ANTHROPIC_API_KEY=test-key GEMINI_API_KEY=test-gemini-key HXAST_PROVIDER=gemini GEMINI_BASE_URL="$GURL"
[ "$(xapi "$BASE_X/api/config" | jq -r .provider)" = "gemini" ] && pass "HXAST_PROVIDER=gemini overrides the default" || fail "forced provider"
start_server "$T/model.out" GEMINI_API_KEY=test-gemini-key HXAST_MODEL=gemini-3.5-flash-lite GEMINI_BASE_URL="$GURL"
[ "$(xapi "$BASE_X/api/config" | jq -r .model)" = "gemini-3.5-flash-lite" ] && pass "HXAST_MODEL picks another Gemini model" || fail "model override"
start_server "$T/nokey.out" HXAST_PROVIDER=gemini
[ "$(xapi "$BASE_X/api/config" | jq -r .botEnabled)" = "false" ] && pass "gemini selected without a key: the bot is off" || fail "gemini without key"

echo "ALL PASSED"
