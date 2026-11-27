#!/usr/bin/env bash
# hxast as an MCP server (stdio, JSON-RPC 2.0): the handshake, the tool list, tool calls, errors, and
# indexing on demand when the repository gets a new commit.
set -euo pipefail

HX="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
eq() { if [ "$2" = "$3" ]; then echo "ok: $1"; else echo "  got:      $2"; echo "  expected: $3"; fail "$1"; fi; }

R="$T/repo"
mkdir -p "$R/shop"
cd "$R"
git init -q && git config user.email t@t && git config user.name t && git config commit.gpgsign false
cat > shop/pricing.py <<'PY'
def bulk_discount(qty):
    """Discount for large orders."""
    return 0.1 if qty > 10 else 0.0
PY
cat > shop/cart.py <<'PY'
from shop.pricing import bulk_discount

def total(qty, price):
    return qty * price * (1 - bulk_discount(qty))
PY
git add -A && git commit -qm first

call() {  # call <id> <tool> <arguments json>
  printf '{"jsonrpc":"2.0","id":%s,"method":"tools/call","params":{"name":"%s","arguments":%s}}\n' "$1" "$2" "$3"
}
{
  echo '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"test","version":"1"}}}'
  echo '{"jsonrpc":"2.0","method":"notifications/initialized"}'
  echo '{"jsonrpc":"2.0","id":2,"method":"tools/list"}'
  call 3 get_context '{"question":"How is bulk_discount used?"}'
  call 4 find_users '{"name":"bulk_discount"}'
  call 5 read_file '{"path":"../../etc/passwd"}'
  call 6 no_such_tool '{}'
  echo 'this is not json'
  echo '{"jsonrpc":"2.0","id":7,"method":"no/such/method"}'
  echo '{"jsonrpc":"2.0","id":8,"method":"ping"}'
  echo '[{"jsonrpc":"2.0","id":9,"method":"ping"},{"jsonrpc":"2.0","method":"notifications/cancelled"}]'
} | "$HX" mcp > "$T/out.jsonl" 2> "$T/err.log"

r() { jq -c "select(type==\"object\" and .id==$1)" "$T/out.jsonl"; }
eq "one reply per request (no reply to notifications)" "$(wc -l < "$T/out.jsonl" | tr -d ' ')" "10"
eq "initialize: protocol version"   "$(r 1 | jq -r .result.protocolVersion)" "2025-06-18"
eq "initialize: server name"        "$(r 1 | jq -r .result.serverInfo.name)" "hxast"
eq "initialize: tools capability"   "$(r 1 | jq -c '.result.capabilities | has("tools")')" "true"
eq "tools/list: get_context first"  "$(r 2 | jq -r '.result.tools[0].name')" "get_context"
eq "tools/list: 14 tools"           "$(r 2 | jq '.result.tools | length')" "14"
eq "tools/list: every tool has an object schema" "$(r 2 | jq '[.result.tools[] | .inputSchema.type == "object"] | all')" "true"
eq "tools/list: read-only"          "$(r 2 | jq '[.result.tools[] | .annotations.readOnlyHint] | all')" "true"
grep -q "indexed" "$T/err.log" || fail "the first call should index HEAD (log: $(cat "$T/err.log"))"
echo "ok: the first call indexed the repository"
r 3 | jq -r '.result.content[0].text' | grep -q 'def bulk_discount(qty):' || fail "get_context should include the definition"
r 3 | jq -r '.result.content[0].text' | grep -q 'in function total' || fail "get_context should include its user"
eq "get_context is not an error"    "$(r 3 | jq .result.isError)" "false"
r 4 | jq -r '.result.content[0].text' | grep -q 'total  shop/cart.py' || fail "find_users: $(r 4)"
echo "ok: find_users finds the caller"
eq "a bad path is a tool error, not a crash" "$(r 5 | jq .result.isError)" "true"
eq "unknown tool: invalid params"   "$(r 6 | jq .error.code)" "-32602"
eq "bad JSON: parse error"          "$(jq -c 'select(type=="object" and .id==null) | .error.code' "$T/out.jsonl")" "-32700"
eq "unknown method"                 "$(r 7 | jq .error.code)" "-32601"
eq "ping"                           "$(r 8 | jq -c .result)" "{}"
eq "a batch gets an array of replies" "$(jq -c 'select(type=="array") | map(.id)' "$T/out.jsonl")" "[9]"

# A new commit: the next session answers about it without a manual update.
printf 'def loyalty_bonus(years):\n    return years * 0.01\n' >> shop/pricing.py
git add -A && git commit -qm "add loyalty bonus"
out=$({ echo '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"1999-01-01"}}'
        call 2 find_symbol '{"name":"loyalty_bonus"}'
        call 3 commit_changes '{}'; } | "$HX" mcp 2>/dev/null)
eq "an unknown protocol version gets the default" "$(jq -r 'select(.id==1) | .result.protocolVersion' <<<"$out")" "2025-06-18"
jq -r 'select(.id==2) | .result.content[0].text' <<<"$out" | grep -q "loyalty_bonus  shop/pricing.py" || fail "new commit: $out"
echo "ok: a new commit is indexed on the next call"
jq -r 'select(.id==3) | .result.content[0].text' <<<"$out" | grep -q "added function loyalty_bonus" || fail "commit_changes: $out"
echo "ok: commit_changes over MCP"

echo "ALL PASSED"
