#!/usr/bin/env bash
# Indexing on a Helios cluster: 'hxast plan-helios' writes the job, the unmodified Helios master hands the
# parse batches to two workers, and "publish" runs after all of them. The result must equal a local index.
set -euo pipefail

abs() { echo "$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"; }
HX=$(abs "$1"); MASTER=$(abs "$2"); WORKER=$(abs "$3")
T="$(mktemp -d)"
PIDS=()
cleanup() { for p in "${PIDS[@]:-}"; do [ -n "$p" ] && kill "$p" 2>/dev/null || true; done; wait 2>/dev/null || true; rm -rf "$T"; }
trap cleanup EXIT
fail() { echo "FAIL: $*"; [ -f "$T/master.log" ] && tail -20 "$T/master.log"; exit 1; }
pass() { echo "ok: $1"; }

for port in 5555 5556 5557 5558 8080; do
  if (exec 3<>"/dev/tcp/127.0.0.1/$port") 2>/dev/null; then
    echo "skipped: port $port is in use (Helios needs 5555-5558 and 8080)"; exit 0
  fi
done

R="$T/repo with space"
mkdir -p "$R/src"
cd "$R"
git init -q && git config user.email t@t && git config user.name t && git config commit.gpgsign false
for i in $(seq 1 40); do printf 'def f%d(x):\n    return x + %d\n' "$i" "$i" > "src/m$i.py"; done
printf 'int main() { return 0; }\n' > src/main.cpp
git add -A && git commit -qm first

# 1. The plan: 41 file contents in 4 batches, then publish (which depends on all of them).
out=$("$HX" plan-helios "$T/job" --batches 4)
grep -q "41 file contents to parse in 4 batch(es)" <<<"$out" || fail "plan: $out"
[ "$(jq length "$T/job/tasks.json")" = 5 ] || fail "tasks.json should have 5 tasks"
[ "$(jq -c '.[] | select(.id=="publish") | .deps | length' "$T/job/tasks.json")" = 4 ] || fail "publish depends on every batch"
pass "plan-helios writes 4 parse tasks and a publish task"

# 2. Run it on Helios: one master, two workers.
(cd "$T" && SCRIPTS_DIR="$T/job/scripts" "$MASTER" "$T/job/tasks.json" > "$T/master.log" 2>&1) &
MPID=$!
PIDS+=("$MPID")
for w in 1 2; do (cd "$T" && MASTER_IP=127.0.0.1 "$WORKER" > "$T/worker$w.log" 2>&1) & PIDS+=("$!"); done
for _ in $(seq 1 60); do kill -0 "$MPID" 2>/dev/null || break; sleep 1; done
kill -0 "$MPID" 2>/dev/null && fail "the master did not finish in 60 s"
wait "$MPID" || fail "the master failed"
grep -q "All 5 tasks processed" "$T/master.log" || fail "master did not process all tasks"
grep -q "TASK FAILED" "$T/master.log" && fail "a task failed"
pass "Helios ran the 5 tasks"

# 3. The commit is indexed, and equals a fresh parse.
"$HX" status | grep -q "(indexed)" || fail "HEAD should be indexed after publish"
"$HX" verify | grep -q "mismatched=0  missing=0" || fail "verify after the cluster run"
pass "the cluster's index equals a fresh parse"

# 4. A second commit: the plan holds only the change.
printf 'def f1(x):\n    return x * 2\n' > src/m1.py
git add -A && git commit -qm second
out=$("$HX" plan-helios "$T/job2")
grep -q "1 file contents to parse in 1 batch(es), then publish (changes since" <<<"$out" || fail "delta plan: $out"
for s in "$T"/job2/scripts/parse-*.sh "$T/job2/scripts/publish.sh"; do sh "$s" > /dev/null; done
"$HX" verify | grep -q "mismatched=0  missing=0" || fail "verify after the second plan"
pass "a later plan holds only what changed"

# 5. Publish refuses when a batch did not run (Helios unblocks dependents of failed tasks).
printf 'def f2(x):\n    return 0\n' > src/m2.py
git add -A && git commit -qm third
"$HX" plan-helios "$T/job3" > /dev/null
if sh "$T/job3/scripts/publish.sh" > /dev/null 2>&1; then fail "publish should refuse without the parsed batch"; fi
"$HX" status | grep -q "(not indexed)" || fail "HEAD must stay unindexed"
pass "publish refuses when a parse task did not run"

echo "ALL PASSED"
