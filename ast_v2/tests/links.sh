#!/usr/bin/env bash
# Symbols in every language, and precise links: each caller and callee must resolve to the right
# definition when several definitions share a name (imports, aliases, self/this, stated types, packages).
set -euo pipefail

HX="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
pass() { echo "ok: $1"; }
eq() {  # eq <label> <actual> <expected>
  if [ "$2" = "$3" ]; then pass "$1"; else echo "  got:      $2"; echo "  expected: $3"; fail "$1"; fi
}

R="$T/repo"
mkdir -p "$R/pkg" "$R/web" "$R/cmd" "$R/lib/money" "$R/eng" "$R/app"
cd "$R"
git init -q && git config user.email t@t && git config user.name t && git config commit.gpgsign false

printf '' > pkg/__init__.py
printf 'def helper():\n    return "util"\n' > pkg/util.py
printf 'def helper():\n    return "other"\n' > pkg/other.py
cat > pkg/main.py <<'EOF'
from pkg import util
from .other import helper as other_helper

class Shop:
    """A shop."""
    rate: float = 0.2

    def total(self):
        return self.tax() + 1

    def tax(self):
        return 2

def run():
    return util.helper()

def run2():
    return other_helper()
EOF
printf 'export function format(x: number): string { return String(x); }\n' > web/util.ts
printf 'export function format(x: number): string { return "#" + x; }\n' > web/fmt.ts
cat > web/app.ts <<'EOF'
import { format } from "./util";
/** Shows a number. */
export function show(n: number) { return format(n); }
export class Box { size = 1; grow(by: number) { return this.size + by; } }
EOF
cat > web/legacy.js <<'EOF'
const helper = require("./helper");
export const scale = (x, k = 2) => x * k;
EOF
printf 'module example.com/shop\n\ngo 1.21\n' > go.mod
printf 'package money\n\n// Add adds.\n// Second line.\nfunc Add(a, b int) int { return a + b }\n' > lib/money/money.go
printf 'package main\n\nimport "example.com/shop/lib/money"\n\nfunc main() { _ = money.Add(1, 2) }\n\nfunc Add() {}\n' > cmd/main.go
printf 'struct A { int total() const; };\n' > eng/a.hpp
printf '#include "a.hpp"\nint A::total() const { return 1; }\n' > eng/a.cpp
printf 'struct B { int total() const; };\nint sum_b(const B& b);\n' > eng/b.hpp
printf '#include "b.hpp"\nint B::total() const { return 2; }\nint sum_b(const B& b) { return b.total(); }\n' > eng/b.cpp
cat > app/Main.java <<'EOF'
package com.shop.app;

import java.util.List;

/** Entry point. */
public class Main {
    private int count;
    public static void main(String[] args) {
        Main m = new Main();
        m.bump();
    }
    void bump() { count++; }
}
EOF
git add -A && git commit -qm links
"$HX" update > /dev/null

sym() {  # sym <path> <jq filter over the file's symbols>
  local lang oid
  oid=$(git rev-parse "HEAD:$1")
  lang=$("$HX" show --json "$1" | jq -r .lang)
  jq -c "$2" ".git/hxast/asts/$lang/${oid:0:2}/$oid.sym.json"
}
users() { "$HX" context --json "Explain this." --focus "$1" 2>/dev/null | jq -c '[.items[] | select(.section=="used_by") | "\(.name // "top")@\(.path)"] | sort'; }
uses() { "$HX" context --json "Explain this." --focus "$1" 2>/dev/null | jq -c '[.items[] | select(.section=="uses") | "\(.name)@\(.path)"] | sort'; }

# ---------------------------------------------------------------- symbols in each language
eq "python: qualified names, fields and docs" "$(sym pkg/main.py '[.symbols[] | .k + ":" + .q] | join(",")')" '"class:Shop,field:Shop.rate,method:Shop.total,method:Shop.tax,function:run,function:run2"'
eq "python: imports with aliases" "$(sym pkg/main.py '[.imports[] | "\(.m)|\(.a)|\(.i)"] | join(",")')" '"pkg|util|util,.other|other_helper|helper"'
eq "typescript: JSDoc and class members" "$(sym web/app.ts '[.symbols[] | .k + ":" + .q + ":" + (.doc // "")] | join(",")')" '"function:show:Shows a number.,class:Box:,field:Box.size:,method:Box.grow:"'
eq "javascript: arrow functions and require()" "$(sym web/legacy.js '[(.symbols[] | .k + ":" + .q), (.imports[] | .m + "=" + .a)] | join(",")')" '"function:scale,./helper=helper"'
eq "go: doc comment runs and packages" "$(sym lib/money/money.go '[.pkg, (.symbols[] | .q + ":" + .doc)] | join(",")')" '"money,Add:Add adds."'
eq "java: package, class, fields, methods" "$(sym app/Main.java '[.pkg, (.symbols[] | .k + ":" + .q)] | join(",")')" '"com.shop.app,class:Main,field:Main.count,method:Main.main,method:Main.bump"'
eq "c++: methods defined outside the class" "$(sym eng/b.cpp '[.symbols[] | .k + ":" + .q] | join(",")')" '"method:B::total,function:sum_b"'
eq "stated variable types" "$(sym eng/b.cpp '[.symbols[] | select(.n=="sum_b") | .vt.b] | .[0]')" '"B"'
eq "every definition has a fingerprint" "$(sym pkg/main.py '[.symbols[] | .h | length == 16] | all')" "true"

# ---------------------------------------------------------------- precise callers
eq "python: a module import picks the right helper"      "$(users pkg/util.py:1)" '["run@pkg/main.py"]'
eq "python: an aliased relative import picks the other"  "$(users pkg/other.py:1)" '["run2@pkg/main.py"]'
eq "python: self.tax() is the method of the same class"  "$(users pkg/main.py:12)" '["total@pkg/main.py"]'
eq "typescript: ./util is util.ts, not fmt.ts"           "$(users web/util.ts:1)" '["show@web/app.ts"]'
eq "typescript: the other format has no callers"         "$(users web/fmt.ts:1)" '[]'
eq "go: money.Add is the package's Add, not the local"   "$(users lib/money/money.go:5)" '["main@cmd/main.go"]'
eq "c++: b.total() with const B& b is B::total"          "$(users eng/b.cpp:2)" '["sum_b@eng/b.cpp"]'
eq "c++: ... and not A::total"                           "$(users eng/a.cpp:2)" '[]'
eq "java: m.bump() with Main m = new Main()"             "$(users app/Main.java:12)" '["main@app/Main.java"]'

# ---------------------------------------------------------------- precise callees
eq "python: run uses util's helper"         "$(uses pkg/main.py:15)" '["helper@pkg/util.py"]'
eq "python: run2 uses other's helper"       "$(uses pkg/main.py:18)" '["helper@pkg/other.py"]'
eq "typescript: show uses util.ts format"   "$(uses web/app.ts:3)" '["format@web/util.ts"]'

# ---------------------------------------------------------------- everyday words in questions
focus_paths() { "$HX" context --json "$1" 2>/dev/null | jq -c '[.items[] | select(.section=="focus") | .path] | unique'; }
eq "an everyday word next to a specific one stays in its file" "$(focus_paths 'How does the Shop total work?')" '["pkg/main.py"]'
eq "an everyday word alone still finds code"   "$(focus_paths 'What does total return?')" '["eng/a.cpp","eng/a.hpp","eng/b.cpp","eng/b.hpp","pkg/main.py"]'

echo "ALL PASSED"
