#!/usr/bin/env bash
# End-to-end test of the v0 promise: after each commit, only changed files are parsed,
# and the index always equals a from-scratch parse.
set -euo pipefail

HX="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT
cd "$T"
git init -q
git config user.email test@example.com
git config user.name test
git config commit.gpgsign false

fail() { echo "FAIL: $*"; exit 1; }
expect() {  # expect <label> <text> <substring>
  if ! grep -q -- "$3" <<<"$2"; then
    echo "--- output ---"; echo "$2"; echo "--------------"
    fail "$1: expected to find '$3'"
  fi
  echo "ok: $1"
}
commit() { git add -A && git commit -q -m "$1" 2>&1; }   # the hook's output arrives on this stream

"$HX" install-hook >/dev/null

# 1. First commit: nothing is indexed yet, so everything is parsed.
mkdir src
cat > src/math_ops.py <<'EOF'
def add(a, b):
    return a + b
EOF
cat > src/util.py <<'EOF'
def greet(name):
    return "hello " + name
EOF
cat > src/main.cpp <<'EOF'
int main() { return 0; }
EOF
echo "# notes" > README.md          # unsupported type, ignored
out=$(commit "first")
expect "first commit parses all 3 source files" "$out" "files=3  parsed=3  reused=0"
expect "unsupported file is ignored"            "$out" "ignored=1"

# 2. Edit one file: only that one is parsed.
cat > src/math_ops.py <<'EOF'
def add(a, b):
    return a + b

def sub(a, b):
    return a - b
EOF
out=$(commit "edit one file")
expect "editing one file parses exactly one" "$out" "files=3  parsed=1  reused=2  changed=1"
expect "changes names the added function" "$("$HX" changes)" "added function sub"

# 3. Revert: the old content is already stored, so nothing is parsed.
out=$(git revert --no-edit HEAD 2>&1)
expect "reverting parses nothing" "$out" "parsed=0  reused=3"
expect "changes after a revert: the function is removed" "$("$HX" changes)" "removed function sub"

# 4. Rename a file without changing it: nothing is parsed.
git mv src/util.py src/helpers.py
out=$(commit "rename")
expect "renaming parses nothing" "$out" "parsed=0  reused=3"
expect "changes shows the rename" "$("$HX" changes)" "(from src/util.py)"
expect "history follows a function back to its first commit" "$("$HX" history src/math_ops.py add)" "added  first"

# 5. Delete a file, add a new one with brand new content.
git rm -q src/main.cpp
echo 'void f() { int x = 1; }' > src/extra.cpp
out=$(commit "delete and add")
expect "one new file is parsed, one removed" "$out" "parsed=1"
expect "removal is reported"                 "$out" "removed=1"

# 6. The AST is readable and contains real structure.
show=$("$HX" show src/math_ops.py)
expect "outline shows the function"  "$show" "function_definition"
expect "outline shows identifiers"   "$show" 'name: identifier "add"'
"$HX" show src/extra.cpp >/dev/null

# 7. A file with a syntax error is still indexed and flagged.
printf 'def broken(:\n    pass\n' > src/bad.py
out=$(commit "syntax error")
expect "broken file is parsed, not rejected" "$out" "parsed=1"
expect "syntax error is flagged" "$("$HX" show src/bad.py)" "has syntax errors"
expect "errors lists the file and line" "$("$HX" errors)" "src/bad.py:1"

# 8. Updating an indexed commit again does nothing.
out=$("$HX" update)
expect "second update is a no-op" "$out" "already indexed"

# 9. The index equals a from-scratch parse.
out=$("$HX" verify)
expect "verify passes" "$out" "mismatched=0  missing=0"

# 10. v1: the context command picks the code a question is about (no model needed).
out=$("$HX" context "Where is greet defined?" 2>&1)
expect "context picks the function the question names" "$out" "def greet(name):"

# 11. Corrupting a stored AST is caught by verify.
oid=$(git rev-parse HEAD:src/math_ops.py)   # a tree that HEAD uses (find's order differs between systems)
f=".git/hxast/asts/python/${oid:0:2}/$oid.jz"
[ -f "$f" ] || fail "no stored tree for src/math_ops.py at $f"
cp "$f" "$T/saved.jz"
printf 'not zlib data' > "$f"
if "$HX" verify >/dev/null 2>&1; then fail "verify should fail after damaging a compressed AST"; fi
echo "ok: verify detects a damaged compressed AST"
cp "$T/saved.jz" "$f"
"$HX" verify > /dev/null || fail "verify passes again once the file is restored"

# 12. v2: a commit is stored as its changes to the previous snapshot, with a full one at least every 32.
expect "a commit is stored as its changes" "$(cat ".git/hxast/snapshots/$(git rev-parse HEAD).json")" '"base"'
for i in $(seq 1 35); do echo "x = $i" > src/counter.py; commit "count $i" > /dev/null; done
max_depth=$(cat .git/hxast/snapshots/*.json | jq -s 'map(.depth // 0) | max')
full=$(cat .git/hxast/snapshots/*.json | jq -s 'map(select(has("base") | not)) | length')
[ "$max_depth" -le 31 ] || fail "snapshot chains must stay below 32 (got $max_depth)"
[ "$full" -ge 2 ] || fail "a full snapshot should be written again after 31 changes (got $full)"
echo "ok: snapshot chains stay short ($full full snapshots, longest chain $max_depth)"
expect "the newest content is what is indexed" "$("$HX" show src/counter.py)" 'integer "35"'
expect "an old commit still reads correctly" "$("$HX" show src/counter.py --rev HEAD~30)" 'integer "5"'
out=$("$HX" verify)
expect "verify passes through the chains" "$out" "mismatched=0  missing=0"

echo "ALL PASSED"
