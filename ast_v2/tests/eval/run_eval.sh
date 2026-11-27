#!/usr/bin/env bash
# Measures the bot: asks every question in questions.json in each context mode and checks the answers.
#
#   bash tests/eval/run_eval.sh <hxast> <sample repo> [mode ...]      modes: tools pack hybrid (default: all three)
#
# Needs a real model key in the environment (GEMINI_API_KEY or ANTHROPIC_API_KEY), exactly like `hxast serve`.
# The repository should be the one made by tests/sample_repo.sh: the expected answers are about its code.
#   HXAST_EVAL_SLEEP=6     seconds to wait between questions (free Gemini keys allow only a few requests a minute)
#   HXAST_EVAL_ONLY=a,b    run only these question ids
#   HXAST_EVAL_OUT=dir     where to write results (default: ./eval-<date>-<time>)
#   HXAST_EVAL_QUESTIONS=f another question set (e.g. tests/eval/nanogpt_questions.json with a nanoGPT clone)
# Output: <dir>/results.jsonl (one line per mode and question, with the answer) and a summary table.
set -euo pipefail

HX="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
REPO="$(cd "$2" && pwd)"
shift 2
MODES=("$@")
[ ${#MODES[@]} -eq 0 ] && MODES=(tools pack hybrid)
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
QUESTIONS="${HXAST_EVAL_QUESTIONS:-$HERE/questions.json}"
SLEEP="${HXAST_EVAL_SLEEP:-6}"
ONLY="${HXAST_EVAL_ONLY:-}"
OUT="${HXAST_EVAL_OUT:-$PWD/eval-$(date +%Y%m%d-%H%M%S)}"
mkdir -p "$OUT"
: > "$OUT/results.jsonl"
T="$(mktemp -d)"
SERVER=""
cleanup() { if [ -n "$SERVER" ]; then kill "$SERVER" 2>/dev/null || true; wait "$SERVER" 2>/dev/null || true; fi; rm -rf "$T"; }
trap cleanup EXIT

now_ms() { perl -MTime::HiRes=time -e 'printf "%d\n", time * 1000'; }

if [ -z "${GEMINI_API_KEY:-}${GOOGLE_API_KEY:-}${ANTHROPIC_API_KEY:-}" ]; then
  echo "Set GEMINI_API_KEY (free) or ANTHROPIC_API_KEY first, as for 'hxast serve'." >&2
  exit 2
fi

start_server() {  # start_server <mode>  -> sets BASE, TOKEN, RB
  if [ -n "$SERVER" ]; then kill "$SERVER" 2>/dev/null || true; wait "$SERVER" 2>/dev/null || true; fi
  HXAST_CONTEXT="$1" HXAST_HOME="$T/home" "$HX" serve --port 0 > "$T/server.out" 2>&1 &
  SERVER=$!
  for _ in $(seq 1 100); do grep -q "hxast UI:" "$T/server.out" 2>/dev/null && break; sleep 0.1; done
  local url; url=$(sed -n 's/^hxast UI:  //p' "$T/server.out")
  [ -n "$url" ] || { cat "$T/server.out" >&2; exit 1; }
  BASE="${url%%/\?t=*}"; TOKEN="${url##*t=}"
  local id; id=$(curl -sS -H "X-HX-Token: $TOKEN" -X POST -d "$(jq -n --arg s "$REPO" '{source:$s}')" "$BASE/api/repos/open" | jq -r .id)
  RB="$BASE/api/repos/$id"
  curl -sS -H "X-HX-Token: $TOKEN" -X POST -d '{}' "$RB/index" > /dev/null
  for rev in $(jq -r '[.questions[].rev // empty] | unique | .[]' "$QUESTIONS"); do   # older commits some questions ask about
    curl -sS -H "X-HX-Token: $TOKEN" -X POST -d "{\"rev\":\"$rev\"}" "$RB/index" > /dev/null
  done
}

N=$(jq '.questions | length' "$QUESTIONS")
for mode in "${MODES[@]}"; do
  case "$mode" in tools|pack|hybrid) ;; *) echo "unknown mode: $mode (use tools, pack or hybrid)" >&2; exit 2 ;; esac
  start_server "$mode"
  echo "== mode $mode ($(sed -n 's/^bot: *//p' "$T/server.out"))"
  for i in $(seq 0 $((N - 1))); do
    spec=$(jq -c ".questions[$i]" "$QUESTIONS")
    id=$(jq -r .id <<<"$spec")
    if [ -n "$ONLY" ] && ! printf ',%s,' "$ONLY" | grep -q ",$id,"; then continue; fi
    body=$(jq -c '{rev: (.rev // ""), messages: [{role: "user", content: .q}], focus: (.focus // null)}' <<<"$spec")
    t0=$(now_ms)
    curl -sS -N -H "X-HX-Token: $TOKEN" -H "Content-Type: application/json" -X POST -d "$body" "$RB/chat" > "$T/chat.ndjson" || true
    ms=$(( $(now_ms) - t0 ))
    # One result line: the answer, the grade and what it cost.
    jq -s -c --argjson spec "$spec" --arg mode "$mode" --argjson ms "$ms" '
      (map(select(.type == "text") | .text) | join("\n\n")) as $answer
      | ($answer | ascii_downcase) as $t
      | [($spec.must // [])[] as $m | select(($t | contains($m | ascii_downcase)) | not) | $m] as $missing
      | [($spec.any // [])[] as $g | select(([$g[] as $alt | select($t | contains($alt | ascii_downcase))] | length) == 0) | ($g | join(" | "))] as $missing_any
      | [($spec.must_not // [])[] as $m | select($t | contains($m | ascii_downcase)) | $m] as $forbidden
      | (map(select(.type == "error") | .message) | join("; ")) as $error
      | (map(select(.type == "done")) | last // {}) as $done
      | {mode: $mode, id: $spec.id, pass: (($missing + $missing_any + $forbidden | length) == 0 and $error == "" and $answer != ""),
         missing: ($missing + $missing_any), forbidden: $forbidden, error: $error,
         rounds: ($done.rounds // 0), tools: (map(select(.type == "tool")) | length),
         tokens_in: ($done.usage.input_tokens // 0), tokens_out: ($done.usage.output_tokens // 0),
         context_tokens: (map(select(.type == "context") | .tokens) | first // 0), ms: $ms, answer: $answer}
    ' "$T/chat.ndjson" > "$T/line.json" 2>/dev/null || echo "{\"mode\":\"$mode\",\"id\":\"$id\",\"pass\":false,\"error\":\"unreadable reply\",\"rounds\":0,\"tools\":0,\"tokens_in\":0,\"tokens_out\":0,\"context_tokens\":0,\"ms\":$ms,\"answer\":\"\",\"missing\":[]}" > "$T/line.json"
    cat "$T/line.json" >> "$OUT/results.jsonl"
    jq -r '"  \(if .pass then "PASS" else "fail" end)  \(.id)  rounds=\(.rounds) tools=\(.tools) in=\(.tokens_in) out=\(.tokens_out) \(.ms)ms\(if .error != "" then "  error: " + .error elif (.missing | length) > 0 then "  missing: " + (.missing | join(", ")) else "" end)"' "$T/line.json"
    sleep "$SLEEP"
  done
done

echo
echo "Summary ($OUT/results.jsonl)"
jq -s -r '
  group_by(.mode) | map({
    mode: .[0].mode, n: length, pass: (map(select(.pass)) | length),
    in: ((map(.tokens_in) | add) / length | floor), out: ((map(.tokens_out) | add) / length | floor),
    rounds: ((map(.rounds) | add) / length * 10 | floor / 10), secs: ((map(.ms) | add) / length / 100 | floor / 10),
    errors: (map(select(.error != "")) | length)})
  | (["mode", "correct", "avg tokens in", "avg tokens out", "avg model calls", "avg seconds", "errors"] | @tsv),
    (.[] | [.mode, "\(.pass)/\(.n)", .in, .out, .rounds, .secs, .errors] | @tsv)
' "$OUT/results.jsonl" | column -t -s $'\t'
