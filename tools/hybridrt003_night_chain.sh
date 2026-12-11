#!/usr/bin/env bash
# Overnight driver for specs/003-hybridrt-rendering (HybridRT rendering pipeline delivery).
#
# Same mechanism as tools/autonomous_chain_loop.sh (which drove docs/rtgi-quality-tasks.md): a coding agent only
# acts when a turn is started, so this script starts the turns, one task per iteration, in the SAME pi session
# so the measurements, retractions and decisions stay in context.
#
# State lives in files, not in the model:
#   specs/003-hybridrt-rendering/tasks.md            the task checkboxes = the state machine
#   specs/003-hybridrt-rendering/verification.md     evidence log, one section per finished task
#   /tmp/hybridrt003/<task>_<timestamp>/             per-task evidence directory
#   /tmp/hybridrt003/progress.log                    one line per iteration
#
# Usage:
#   bash tools/hybridrt003_night_chain.sh [max_iterations]        (default 20)
#   bash tools/hybridrt003_night_chain.sh --preflight             check the starting state only
#   touch /tmp/hybridrt003/STOP                                   stop after the current iteration
#   CHAIN_MODEL=openai/gpt-6.1-sol bash tools/hybridrt003_night_chain.sh 20
#   CHAIN_SESSION=hybridrt003                                     session id (separate from interactive use)
set -uo pipefail
cd "$(dirname "$0")/.." || exit 1

MAX_ITER=${1:-20}
MODEL=${CHAIN_MODEL:-openai/gpt-6.1-sol}
SESSION=${CHAIN_SESSION:-hybridrt003}
WORK=/tmp/hybridrt003
LOG="$WORK/progress.log"
mkdir -p "$WORK"

# Note: bash 3.2 (macOS) fails to parse a quoted heredoc *inside* $( ) when its body contains an
# apostrophe ("unexpected EOF while looking for matching `'`"), so the prompt is read with `read -d ''`
# instead of command substitution.
read -r -d '' PROMPT <<'PROMPT_EOF' || true
AUTONOMOUS ITERATION for specs/003-hybridrt-rendering (HybridRT rendering pipeline delivery).

Read, in this order: specs/003-hybridrt-rendering/tasks.md (state machine), spec.md (SC-01..SC-04 and FR-01..FR-05),
plan.md (current pipeline map), contracts/signals.md, data-model.md, research.md, quickstart.md,
docs/pt-reference-views.md, the evidence log specs/003-hybridrt-rendering/verification.md, and the previous
feature's evidence ../../specs/002-rtxpt-hybrid-pipeline/verification.md (outside the worktree; it contains the
measurements, retractions and decision records this work builds on). Then execute exactly ONE unchecked task
from tasks.md - the earliest one in the dependency order stated there - and finish it end to end.

Hard rules for this iteration:
1. Never run git commit / reset --hard / checkout -- / clean. Do not touch the user's existing uncommitted work.
   The Sponza asset, its references and the mirror material are read-only inputs: do not edit resources/.
2. Never end the turn with an unfinished experiment in the tree. Finish it, or revert it and rebuild.
3. End green: "bash tools/rt_effect_regression.sh" must print VERDICT: PASS (it exits non-zero on any gate
   failure, missing reference or capture failure), tools/run_rtgi_furnace.sh must be 4 PASS/DIAG-OK and
   python3 tools/check_rhi_boundary.py --root . must be 3/3, and both build trees must compile
   (build-macos-xcode26 Release via ninja -f build-Release.ninja Demo:Release, projects/build-macos-xcode27
   Debug via cmake --build). If you cannot get green, revert, record why, and leave the task unchecked with the
   measured numbers written into it.
4. Numbers come before conclusions. Measure with the existing instruments (tools/rt_effect_regression.sh,
   rtgi_light_events.py, rtgi_switch_stability.py, rt_sharc_pairs.py, rt_step_parity.py, rt_temporal_stability.py,
   the MGIP_* env diagnostics, --dump-frame-hdr / --dump-at-frame, and the ReferencePT). Never attribute a gap to
   a stage without an ablation that separates it. If a previous claim in verification.md turns out to be wrong,
   retract it explicitly in the same section.
5. A threshold in spec.md is never relaxed. SC-02's "<= 73 frames" is a target: if the measured recovery is
   longer, record the measured value and leave the task open rather than widening the criterion.
6. Platform honesty: Metal is what this host can verify. Vulkan here has no ray-query device (KosmicKrisp reports
   apiVersion 1.3 and no VK_KHR_ray_query) and there is no Windows host for D3D12. For T015/T016 do exactly what
   the environment allows (for example build-configuration isolation, capability reporting, and the recorded
   failure mode) and leave the run evidence open with the blocker written down. Never report a backend result that
   was not produced on that backend.
7. Evidence: every run writes into its own directory /tmp/hybridrt003/<task>_<timestamp>/ with run.txt,
   captures.txt (cameras, args, sample counts, reference hashes) and metrics.json (the numbers the task asserts).
   T002 additionally requires these three artifacts plus reference hashes for the frozen baseline.
8. Append one section to specs/003-hybridrt-rendering/verification.md per finished task: task id, the exact
   command, camera/scene/sample budget, metrics, failure frames, and the decision or retraction. Tick the
   checkbox in tasks.md only when the task's own acceptance text is met; otherwise leave it unchecked and write
   the measured numbers and the blocker into the task line.
9. Where a product decision is needed, build a compact evidence packet (goal, current numbers with the one
   command that reproduces them, options with cost and risk, the pre-declared acceptance, and what would falsify
   each option), ask the decider with: pi --model gemini/gemini-4-neon -p "<packet>" ; then record the question,
   the options, the answer verbatim, your own decision and the measurement that later validates it. If the
   decider is unavailable, record that and decide with the project's stated priority (image quality first,
   performance deferred by the user).
10. Print as the last line exactly one of:
    "NEXT: <task id> <goal>"      the next task to execute (normal case).
    "NEXT: DONE"                  every task in tasks.md is either ticked or recorded with a blocker.
    "NEXT: BLOCKED <reason>"      ONLY when the chain itself cannot proceed at all (the environment lost a
                                  capability the remaining tasks all need). A task whose own acceptance is not
                                  met is NOT a chain block: record the measured value in tasks.md and
                                  verification.md, leave the checkbox unchecked, and continue with the next
                                  task in the dependency order - for example T008 measuring 146 frames against
                                  the <=73 target is a recorded result that T010/T011 then work on, not a stop.
PROMPT_EOF

if [ "${1:-}" = "--preflight" ]; then
  echo "== preflight (spec 003) =="
  fail=0
  for f in captures/pt_reference/sponza_cloister_ref8192.pfm \
           captures/pt_reference/sponza_dark_corridor_ref1024.pfm \
           captures/pt_reference/sponza_balcony_ref1024.pfm \
           captures/pt_reference/emitter_room_ref1024.pfm \
           captures/pt_reference/emitter_room_ref4b_1024.pfm \
           captures/pt_reference/multilight_ref512.pfm \
           captures/pt_reference/sponza_mirror_asset.marker; do
    if [ -f "$f" ]; then echo "ok   $f"; else echo "MISS $f"; fail=1; fi
  done
  [ -x build-macos-xcode26/Release/Demo ] && echo "ok   Release/Demo" || { echo "MISS Release/Demo"; fail=1; }
  for f in specs/003-hybridrt-rendering/tasks.md specs/003-hybridrt-rendering/spec.md \
           specs/003-hybridrt-rendering/verification.md docs/pt-reference-views.md \
           ../../specs/002-rtxpt-hybrid-pipeline/verification.md; do
    [ -f "$f" ] && echo "ok   $f" || { echo "MISS $f"; fail=1; }
  done
  for t in rt_effect_regression.sh run_rtgi_furnace.sh rtgi_light_events.py rtgi_switch_stability.py \
           rt_sharc_pairs.py rt_step_parity.py rt_temporal_stability.py; do
    [ -f "tools/$t" ] && echo "ok   tools/$t" || { echo "MISS tools/$t"; fail=1; }
  done
  bash tools/rt_effect_regression.sh --no-build >"$WORK/preflight_harness.log" 2>&1 \
    && echo "ok   harness VERDICT: PASS" || { echo "MISS harness not green (see $WORK/preflight_harness.log)"; fail=1; }
  bash tools/run_rtgi_furnace.sh >"$WORK/preflight_furnace.log" 2>&1 \
    && echo "ok   furnace green" || { echo "MISS furnace (see $WORK/preflight_furnace.log)"; fail=1; }
  python3 tools/check_rhi_boundary.py --root . >/dev/null 2>&1 \
    && echo "ok   boundary 3/3" || { echo "MISS boundary"; fail=1; }
  [ -n "$(pi --list-models 2>/dev/null | grep -F "$MODEL")" ] && echo "ok   executor model $MODEL" \
    || { echo "WARN executor model '$MODEL' not listed; the chain will fall back to the default model"; }
  [ "$fail" -eq 0 ] && echo "preflight PASS" || echo "preflight FAIL"
  exit "$fail"
fi

i=0
blocked=0
while [ "$i" -lt "$MAX_ITER" ]; do
  i=$((i + 1))
  [ -f "$WORK/STOP" ] && { echo "[chain] STOP file present, exiting"; break; }
  stamp=$(date '+%Y-%m-%d %H:%M:%S')
  printf '%s iteration %d/%d start\n' "$stamp" "$i" "$MAX_ITER" | tee -a "$LOG"
  out="$WORK/iter_${i}.log"
  args=(--print --session-id "$SESSION")
  if [ -n "$MODEL" ]; then args+=(--model "$MODEL"); fi
  timeout 7200 pi "${args[@]}" "$PROMPT" >"$out" 2>&1
  rc=$?
  tail -3 "$out" | tee -a "$LOG"
  printf '%s iteration %d exit=%d\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$i" "$rc" | tee -a "$LOG"
  if grep -q "NEXT: DONE" "$out" 2>/dev/null; then echo "[chain] reported DONE, exiting"; break; fi
  # A "NEXT: BLOCKED" line means the *chain* cannot proceed (environment/capability), not that one task's
  # acceptance was missed. Require three consecutive ones before stopping, so a single blocked attempt cannot
  # end the night (that is what happened on 2026-12-10 05:00 with T008: 146 frames vs the <=73 target is a
  # recorded measurement for T010/T011 to work on, not a reason to stop).
  if grep -q "NEXT: BLOCKED" "$out" 2>/dev/null; then
    blocked=$((blocked + 1))
    echo "[chain] blocked ($blocked/3) - see $out"
    [ "$blocked" -ge 3 ] && { echo "[chain] three consecutive blocks, exiting"; break; }
  else
    blocked=0
  fi
  sleep 5
done
echo "[chain] finished after $i iteration(s); see $LOG"
