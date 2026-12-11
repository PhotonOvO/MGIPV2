#!/usr/bin/env bash
# Overnight driver for the RTGI quality list (docs/rtgi-quality-tasks.md).
#
# Why this exists: a coding agent only acts when a turn is started, so it cannot schedule itself. This
# script starts the turns. Each iteration continues the SAME pi session, so the plan, the retracted
# measurements and the decision records stay in context instead of being re-derived every time.
#
# State lives in files, not in the model:
#   docs/rtgi-quality-tasks.md                        the task checkboxes = the state machine
#   ../specs/002-rtxpt-hybrid-pipeline/verification.md evidence rows (one per finished item)
#   /tmp/rtgi_quality/<item>_<timestamp>/              per-run evidence directory
#   /tmp/effect_chain/progress.log                     one line per iteration
#
# Usage:
#   bash tools/autonomous_chain_loop.sh [max_iterations]   (default 40)
#   touch /tmp/effect_chain/STOP                            stop after the current iteration
#   CHAIN_MODEL=openai/gpt-6.1-sol bash tools/autonomous_chain_loop.sh 40   use a different executor
#
# Guardrails enforced by the prompt on every iteration: no git commit/reset/checkout/clean, no unfinished
# experiment left in the tree, every iteration ends green (rt_effect_regression.sh VERDICT: PASS + furnace +
# boundary), one item per iteration, its own acceptance criterion, evidence directory, decision record.
set -uo pipefail
cd "$(dirname "$0")/.." || exit 1

MAX_ITER=${1:-40}
MODEL=${CHAIN_MODEL:-}
SESSION=${CHAIN_SESSION:-}
WORK=/tmp/effect_chain
LOG="$WORK/progress.log"
mkdir -p "$WORK" /tmp/rtgi_quality

PROMPT=$(cat <<'PROMPT_EOF'
AUTONOMOUS ITERATION for docs/rtgi-quality-tasks.md (RTGI quality iteration list).

Read docs/rtgi-quality-tasks.md in full, then the evidence already collected in
../specs/002-rtxpt-hybrid-pipeline/verification.md (the worktree has no specs/ directory). Execute exactly
ONE unchecked item from rtgi-quality-tasks.md - the earliest one that is not blocked - and finish it end to
end.

Hard rules for this iteration:
1. Never run git commit / reset --hard / checkout -- / clean. Do not otherwise touch the user's tree.
2. Never end the turn with an unfinished experiment in the tree. Finish it, or revert it and rebuild.
3. End green: "bash tools/rt_effect_regression.sh" must report VERDICT: PASS (it exits non-zero on any gate
   failure, missing reference or capture failure), furnace must be 4 PASS and the boundary check 3/3. If you
   cannot get green, revert, record why, and leave the item unchecked with the reason written into it.
4. Use the item's own acceptance text as the criterion. Do not invent a looser one.
5. Evidence: write every run into its own directory /tmp/rtgi_quality/<item>_<timestamp>/ and append a section
   to verification.md with the command, camera, sample counts, metrics, and any failure frames.
6. Where a decision is needed, build a compact evidence packet (goal, current numbers with the one command
   that reproduces them, options with cost and risk, the pre-declared acceptance, and what would falsify each
   option), ask the decider with: pi --model gemini/gemini-4-neon -p "<packet>" ; then record the question,
   the options, the answer verbatim, your own final decision and reason, and the measurement that later
   validates it.
7. If an item needs a capability that does not exist yet (for example a scripted moving emitter), implement the
   minimum capability, keep it CLI or env gated, document it - that is part of the item, not a blocker.
8. Tick the item in docs/rtgi-quality-tasks.md only when its acceptance is met; if it fails, leave it
   unchecked and write the measured numbers into the item so the next iteration starts from them.
9. Print as the last line: "NEXT: <item> <goal>" or "NEXT: DONE" or "NEXT: BLOCKED <reason>".
PROMPT_EOF
)

if [ "${1:-}" = "--preflight" ]; then
  echo "== preflight =="
  fail=0
  for f in captures/pt_reference/sponza_cloister_ref8192.pfm \
           captures/pt_reference/emitter_room_ref1024.pfm \
           captures/pt_reference/multilight_ref512.pfm; do
    if [ -f "$f" ]; then echo "ok   $f"; else echo "MISS $f"; fail=1; fi
  done
  [ -x build-macos-xcode26/Release/Demo ] && echo "ok   Release/Demo" || { echo "MISS Release/Demo"; fail=1; }
  [ -f docs/rtgi-quality-tasks.md ] && echo "ok   docs/rtgi-quality-tasks.md" || { echo "MISS task list"; fail=1; }
  pi --list-models 2>/dev/null | grep -q "gemini/gemini-4-neon" && echo "ok   decider model" || { echo "MISS decider"; fail=1; }
  bash tools/rt_effect_regression.sh --no-build >/tmp/effect_chain/preflight_harness.log 2>&1 \
    && echo "ok   harness VERDICT: PASS" || { echo "MISS harness not green (see /tmp/effect_chain/preflight_harness.log)"; fail=1; }
  [ "$fail" -eq 0 ] && echo "preflight PASS" || echo "preflight FAIL"
  exit "$fail"
fi

i=0
while [ "$i" -lt "$MAX_ITER" ]; do
  i=$((i + 1))
  [ -f "$WORK/STOP" ] && { echo "[chain] STOP file present, exiting"; break; }
  stamp=$(date '+%H:%M:%S')
  printf '%s iteration %d/%d start\n' "$stamp" "$i" "$MAX_ITER" | tee -a "$LOG"
  out="$WORK/iter_${i}.log"
  args=(--print)
  if [ -n "$SESSION" ]; then args+=(--session "$SESSION"); else args+=(--continue); fi
  if [ -n "$MODEL" ]; then args+=(--model "$MODEL"); fi
  timeout 7200 pi "${args[@]}" "$PROMPT" >"$out" 2>&1
  rc=$?
  tail -3 "$out" | tee -a "$LOG"
  printf '%s iteration %d exit=%d\n' "$(date '+%H:%M:%S')" "$i" "$rc" | tee -a "$LOG"
  if grep -q "NEXT: BLOCKED" "$out" 2>/dev/null; then echo "[chain] blocked, exiting"; break; fi
  if grep -q "NEXT: DONE" "$out" 2>/dev/null; then echo "[chain] reported DONE, exiting"; break; fi
  sleep 5
done
echo "[chain] finished after $i iteration(s); see $LOG"
