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
f=$(find .git/hxast/asts -name '*.json' | sed -n 1p)   # sed reads everything, so find never gets a broken pipe
echo '{"v":1,"tampered":true}' > "$f"
if "$HX" verify >/dev/null 2>&1; then fail "verify should fail after tampering"; fi
echo "ok: verify detects a corrupted AST"

echo "ALL PASSED"
