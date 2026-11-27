#!/usr/bin/env bash
# Checks the context builder without any model: for each question in questions.json, does the context
# pack itself contain the facts the answer needs (every 'must' string)? No key, no network.
#
#   bash tests/eval/coverage.sh <hxast> <repo> [budget]
#   HXAST_EVAL_QUESTIONS=file   another question set (default questions.json, about tests/sample_repo.sh)
#
# A question whose pack holds every 'must' string can be answered from the pack alone ("pack" mode).
# The others need the tools (or a better pack). 'any' and 'must_not' are about the wording of an
# answer, so they are not checked here.
set -euo pipefail

HX="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
REPO="$(cd "$2" && pwd)"
BUDGET="${3:-6000}"
QUESTIONS="${HXAST_EVAL_QUESTIONS:-$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/questions.json}"
T="$(mktemp -d)"
SERVER=""
cleanup() { if [ -n "$SERVER" ]; then kill "$SERVER" 2>/dev/null || true; wait "$SERVER" 2>/dev/null || true; fi; rm -rf "$T"; }
trap cleanup EXIT

env -u ANTHROPIC_API_KEY -u GEMINI_API_KEY -u GOOGLE_API_KEY HXAST_HOME="$T/home" "$HX" serve --port 0 > "$T/server.out" 2>&1 &
SERVER=$!
for _ in $(seq 1 100); do grep -q "hxast UI:" "$T/server.out" 2>/dev/null && break; sleep 0.1; done
URL=$(sed -n 's/^hxast UI:  //p' "$T/server.out"); BASE="${URL%%/\?t=*}"; TOKEN="${URL##*t=}"
ID=$(curl -sS -H "X-HX-Token: $TOKEN" -X POST -d "$(jq -n --arg s "$REPO" '{source:$s}')" "$BASE/api/repos/open" | jq -r .id)
RB="$BASE/api/repos/$ID"
curl -sS -H "X-HX-Token: $TOKEN" -X POST -d '{}' "$RB/index" > /dev/null
for rev in $(jq -r '[.questions[].rev // empty] | unique | .[]' "$QUESTIONS"); do   # older commits some questions ask about
  curl -sS -H "X-HX-Token: $TOKEN" -X POST -d "{\"rev\":\"$rev\"}" "$RB/index" > /dev/null
done

N=$(jq '.questions | length' "$QUESTIONS")
covered=0; tokens=0
for i in $(seq 0 $((N - 1))); do
  spec=$(jq -c ".questions[$i]" "$QUESTIONS")
  args=(--data-urlencode "q=$(jq -r .q <<<"$spec")" --data-urlencode "budget=$BUDGET" --data-urlencode "rev=$(jq -r '.rev // "HEAD"' <<<"$spec")")
  if jq -e '.focus' <<<"$spec" > /dev/null; then
    args+=(--data-urlencode "path=$(jq -r .focus.path <<<"$spec")" --data-urlencode "start=$(jq -r .focus.start_line <<<"$spec")"
           --data-urlencode "end=$(jq -r .focus.end_line <<<"$spec")")
  fi
  curl -sS -G -H "X-HX-Token: $TOKEN" "$RB/context" "${args[@]}" > "$T/pack.json"
  line=$(jq -r --argjson spec "$spec" '
    (.text | ascii_downcase) as $t
    | [($spec.must // [])[] as $m | select(($t | contains($m | ascii_downcase)) | not) | $m] as $missing
    | "\(if ($missing | length) == 0 then "covered" else "missing" end)\t\(.tokens)\t\($spec.id)\t\($missing | join(", "))"' "$T/pack.json")
  case "$line" in covered*) covered=$((covered + 1)) ;; esac
  tokens=$((tokens + $(cut -f2 <<<"$line")))
  printf '%s\n' "$line"
done | tee "$T/lines.tsv" | column -t -s $'\t'
covered=$(grep -c '^covered' "$T/lines.tsv" || true)
avg=$(awk -F'\t' '{s += $2} END {printf "%d", s / NR}' "$T/lines.tsv")
echo
echo "packs that hold every fact the answer needs: $covered/$N   (average pack: $avg tokens, budget $BUDGET)"
