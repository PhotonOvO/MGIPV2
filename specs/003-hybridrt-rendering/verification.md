# Verification — HybridRT rendering pipeline delivery (003)

Evidence log for `tasks.md`. One section per finished task: the task id, the command that reproduces it, the
camera/scene/sample budget, the metrics, any failure frames, and — when a threshold was not met — the measured
numbers instead of a relaxed threshold.

Shared rules for every entry:

- Baseline before changing anything: `bash tools/rt_effect_regression.sh` (non-zero on any gate failure, missing
  reference or capture failure) plus `tools/run_rtgi_furnace.sh` (4 PASS/DIAG-OK) and
  `python3 tools/check_rhi_boundary.py --root .` (3/3).
- References, cameras and hashes: `docs/pt-reference-views.md`. A reference regenerated against a different
  asset is not comparable; the mirror asset identity is in `captures/pt_reference/sponza_mirror_asset.marker`.
- Platform coverage is reported per backend. Metal is verified on this host; Vulkan here has no ray-query
  device; D3D12 has no Windows host. Those stay **open**, they are never inferred from source inspection.
- Nothing in this file may widen a gate to make a run pass. A gate is either met, or the measured value and the
  reason are recorded and the task stays open.

## Baseline carried in from 002 (2026-12-08, current build)

`bash tools/rt_effect_regression.sh --no-build` → `VERDICT: PASS`, no run has been recorded yet for 003
itself; the numbers below are the state the chain starts from and are re-frozen by T002:

```
Sponza Step 8        p50 +1.4%  nb +0.49 pp  chroma -0.7%
Step 2 guard         gap +14.7 pp (band +10..+19)  nb +10.41 pp (<= +13)
emitter room x4      -1.6 / +7.9 / +0.8 / -0.5%
128 lights           mean -2.2%  p99.9 -13.4%
region budget        vault +4%  far wall (mirror) +3%  floor -1%
Mirror ROI           +3.4%  detail 0.1493 vs reference 0.1568
SHaRC tail           +1.4%   (diagnostic, band -1..+4 at the 8-vertex budget)
balcony / corridor   -5.6% / -0.3%   (gates +/-12%)
```

Build: `build-macos-xcode26` Release (Ninja) and `projects/build-macos-xcode27` Debug (Xcode). Defaults that the
baseline assumes: `rtgiBounceCount = 8`, `rtgiResolutionScale = 1.0`, reflection spatial iterations 2, 4
reflection rays/px, harness captures run with `--ibl`.

## T001 — Pipeline map calibrated against source and actual Metal frame commands (2026-12-09)

**Decision: complete T001 only.** Updated `plan.md` to distinguish preset intent, logical schedule bits,
DDGIConfig/legacy runtime gates, recorded kernels, reconstruction and the live combine. Corrected the stale
view-evidence section in `docs/pt-reference-views.md`. No renderer, shader, RHI, asset, reference or threshold
was changed. No product choice was required, so no decider consultation was needed. T002 and all later tasks
remain unchecked; prerequisite regression runs here are not T002's frozen-baseline acceptance or full SC-01.

### Evidence identity and commands

Evidence root / run ID: **`/tmp/hybridrt003/T001_20261209_232102/`**. Root `run.txt`, `captures.txt` and
`metrics.json` index the commands, cameras/budgets/reference hashes and asserted numbers. Sub-runs also keep
those three artifacts. The baseline's nine raw PFM frames were copied into `baseline/frames/` so later runs
against `/tmp/effect_regression/` cannot overwrite this task's evidence.

- **T001-S01**: `source-schedule.json`, `source-identity.sha256`, `user-work-before.patch`. HEAD `b86b92e` plus
  the existing dirty implementation, **not** clean HEAD. Release binary SHA-256
  `125f0177b9700e7b21f590f4d839c4717b7ff8b5bc9b6a9407e7f70087f96204`.
- **T001-M:s0…s8 / T001-M:reference**: `schedule_retry/<case>/frame.gputrace`, `demo.log`, `events.txt`,
  `event-groups.txt`, `metrics.json`, `final.pfm` and handshake markers. These are actual Metal captures,
  not inferred GPU execution from a CPU schedule or timestamp window.
- **T001-G01**: `baseline/console.log`, `baseline/run.txt`, `baseline/metrics.json`, `baseline/frames/`.
- **T001-G02**: `final-furnace/console.log`, per-mode logs and `metrics.json`.
- **T001-G03**: `boundary.log`, `build-release.log`, `build-ninja-debug.log`, `build-xcode-debug.log` and `.rc`
  files; `inputs-before.sha256` / `inputs-after-check.txt` check read-only input identity.

Host: macOS **27.3 (26C5056a)**, arm64, Apple **M3 Ultra (60 GPU cores), Metal 4**, Xcode **27.2 (27B52)**,
macOS SDK **27.2**. Build-directory names are not claims about the current SDK version. These are execution/
image gates, not performance measurements; no new API/shader-validation matrix was run or claimed.

Exact commands, from the worktree root (per-launch full argv and gpucapture commands are in each `run.txt`):

```sh
E=/tmp/hybridrt003/T001_20261209_232102
RUN_ID=T001_baseline RUN_DIR="$E/baseline" bash tools/rt_effect_regression.sh
(cd build-macos-xcode26 && ninja -f build-Release.ninja Demo:Release)
(cd build-macos-xcode26 && ninja -f build-Debug.ninja Demo:Debug)
cmake --build projects/build-macos-xcode27 --config Debug --target Demo
c++ -std=c++20 -I. "$E/schedule_source.cpp" \
  render/rt/intro/IntroStepPresets.cpp render/rt/intro/IntroHybridPipeline.cpp \
  -o "$E/schedule_source"
"$E/schedule_source" > "$E/source-schedule.json"
python3 "$E/audit_schedule_retry.py"
bash tools/run_rtgi_furnace.sh all
python3 tools/check_rhi_boundary.py --root .
python3 "$E/summarize.py"
shasum -a 256 -c "$E/inputs-before.sha256"
git diff --check
```

The archived capture wrapper uses the existing app capture-sync protocol, then runs these existing tools:

```sh
# Example: s8; other cases substitute --intro-step=0..7, or --pt-reference --pt-ref-samples=4096.
MTL_CAPTURE_ENABLED=1 ./build-macos-xcode26/Release/Demo \
  --backend=metal --automation=rt-sponza-cloister --hidden-window --no-ui --auto-exit --ibl \
  --warmup-frames=8 --motion-frames=2 --hold-frames=24 --with-test-lights --static-test-lights \
  --capture-sync-dir="$E/schedule_retry/s8/sync" --capture-sync-timeout-ms=180000 \
  --metrics-output="$E/schedule_retry/s8/metrics.json" \
  --dump-frame-hdr="$E/schedule_retry/s8/final.pfm" --intro-step=8
# At first-still.ready.json, before acknowledging that boundary:
gpucapture start --pid <Demo_PID> --count 1 --output "$E/schedule_retry/s8/frame.gputrace"
# The wrapper acknowledges subsequent frame handshakes and holds arm-settled until download finishes.
gpudebug --oneshot -q -t "$E/schedule_retry/s8/frame.gputrace" \
  -c 'go commands/cb0' -c 'list --all' -c 'find temporal' -c 'find spatial' -c 'find Reference'
```

### Camera, scene and sample budget

Schedule matrix: Sponza (unchanged perfect-white mirror), pose **(8,6.2,-5.2), yaw 168°, pitch −5°**,
1920×1080, 128 static analytic point lights, IBL on. This automation pose does not move. Capture starts at
first-still, automation frame **10**, and spans the following present boundary; final dumps are frame **33**.
The stable metrics window contains **26** frames. RT defaults: scale **1.0**, **8 vertices**, **4 diffuse +
4 reflection rays/px** where enabled; indirect diffuse/reflection spatial iterations **3/2**. Reference path
audit uses **4096 target spp**, 32-sample blocks and finishes at **1088/4096 spp**: it is **not converged and
is never used as an image reference**. Step 4–6 M=1 and Step 7–8 M=8 are preset/config source values; kernel
capture alone does not measure the CBV candidate count.

G01 budgets are those in `baseline/captures.txt`: cloister Step 8 and the two extra views 8/2/300 frames;
Steps 2/3 and room rows 6/2/200; 128-light Step 8 8/2/120. The room uses
`tests/assets/emitter_room/emitter_room.gltf` and the default cloister pose. The extra views use exactly the
camera overrides in `docs/pt-reference-views.md`. Stored references remain cloister **8192 spp**, room **1024
spp at 8b and 4b**, multilight **512 spp**, balcony/corridor **1024 spp**. All six current reference hashes
match that document; Sponza glTF/bin, the mirror marker, room input and all reference PFM hashes remain
unchanged. Obsolete reference files were hashed for immutability only, not used for gates. The harness's
`D4, matched 4b` row name is historical: the reference is 4b but the current RT default is 8 vertices. Its
passing row is not evidence of a currently matched-depth estimator; T005 must keep those budgets distinct.

### Measured schedule and recorded work

All **10/10** runtime mode/step/pass_count/mask tuples match the compiled source enumerator; all **10/10**
sets of the key light-transport kernels match the source-selected paths. Counts below are logical schedule
items, **not** total GPU dispatches. Full kernel names and dispatch geometry are in the M-case artifacts.

| case | logical count / Intro mask | key recorded transport |
|---|---|---|
| 0 | 4 / `0x00` | Flax probe path; no independent RTAO / screen RTGI / RT reflection |
| 1 | 5 / `0x08` | probe path + `CS_TraceRTAO` |
| 2 | 7 / `0x18` | `CS_TraceRTGI`; **no** RTAO or RT Direct dispatch |
| 3 | 7 / `0x1C` | `CS_TraceRTGI` + `CS_TraceRTReflection` |
| 4 | 7 / `0x1F` | stochastic direct + split GI/reflection, no SHaRC |
| 5 | 9 / `0x1F` | stochastic direct + SHaRC update/resolve + split GI/reflection |
| 6 | 8 / `0x1F` | stochastic direct + SHaRC update/resolve + `CS_IntroIndirectPT` |
| 7 | 8 / `0x1F` | same kernel set as 6; Streaming RIS configured by the preset |
| 8 | 8 / `0x1F` | `CS_ReSTIRDIReuse` + `CS_ReSTIRDISpatial` + SHaRC update/resolve + unified indirect |
| Reference | 4 / `0x1F`, step sentinel 9 | `CS_ReferencePathTrace`; no realtime RT/SHaRC kernels |

Specific observations, with no image-gap attribution:

- **M:s2** has RTAO/DirectLighting logical bits but neither dispatches: `introApplyStepPresetToConfig` and
  runtime activation gates differ from the logical mask. The legacy feature schedule suppresses SSR even
  though Intro's Step 2 mask does not. This is documented, not silently "fixed" outside T001.
- **M:s5 → M:s6** changes the split trace group from **3 dispatches** (including tile classification) to
  **1 unified dispatch**. SHaRC update is **60×34×1** groups (480×270 training grid), resolve **1024×1×1**,
  unified indirect **240×135×1**. Two output lanes remain; one dispatch does not mean one combined signal.
- **M:s8** direct group has **8 dispatches** (two ReSTIR kernels plus direct reconstruction), indirect
  denoise **7** (two temporal + five spatial). Cache update/resolve precede indirect tracing; direct
  lighting/reconstruction precedes cache training in the actual frame. The live combine is
  `GPUDrivenLightPass` / `shader.light.slang`, not the scaffold `intro_deferred_combine.slang`.
- Across the 26-frame telemetry window, Steps 0–3 report CSM/atlas executed **26/26**, while 4–8 and
  Reference report both **0 executed / 26 suppressed**. At the captured frame, even the former shadow
  groups contain **no draws**. The executed counter is a gate-entry count, not proof of recorded draws.
  SSR is **0/26** (executed/suppressed) on 2–8 and Reference; GTAO is **0/0** throughout because disabled
  before its suppression check. Do not convert 0/0 into a substitute-replacement claim.
- GI traced-pixel counters are **62,208,000** for each enabled lane (diffuse on 2–8; specular on 3–8).
  SHaRC queries are **270,500,565** on 5 and **203,261,658** on each of 6–8. Reference's realtime telemetry
  remains invalid/zero, not a PT sample counter. `restir.reuse_rate=0` is a fixed placeholder even when the
  two ReSTIR kernels execute; no reuse-rate measurement is claimed.

### Green prerequisite measurements

| check / metric | measured | result |
|---|---|---|
| G01 effect regression | `VERDICT: PASS`, exit 0 | PASS |
| cloister Step 8, display-domain p50 / near-black / chroma | **+1.39% / +0.492 pp / −0.67%** | PASS |
| Step 2 relative guard / near-black | **+14.718 pp / +10.410 pp** (bands +10…+19 / ≤13) | PASS |
| room p50: Step 4 / matched-4b / Step 8 / no-SHaRC | **−1.65 / +7.94 / +0.83 / −0.52%** | PASS |
| 128 lights, linear mean / P99.9, mirror excluded | **−2.189% / −13.373%** | PASS (≤15% / ≤30%) |
| same 128-light frame, mirror inclusive | **−2.551% / −13.233%** | reported separately |
| linear regional mean: vault / mirror / floor | **+3.610 / +3.369 / −0.784%** | PASS (±15%) |
| mirror detail diagnostic, mean abs horizontal luma gradient / mean | **0.15004 vs PT 0.15684** | diagnostic only |
| SHaRC room display-p50 tail diagnostic | **+1.363%** | PASS (−1…+4) |
| balcony mean; top / middle / bottom | **−5.594%; −6.929 / −6.866 / −2.934%** | PASS (±12% each) |
| corridor mean; top / middle / bottom | **−0.289%; −0.093 / −0.366 / −0.420%** | PASS (±12% each) |
| default editor scene-load guard | no URI escapes; scene decoded / first frame rendered | PASS |
| G02 standalone furnace | **4 PASS**: miss meanE 3.13580; hit 3.14062; refwhite 3.14159; tint G/R=B/R=0.25000 | PASS |
| furnace diagnostics | hitgray meanE 0.39720 `DIAG-OK`; normal meanE 0.21286 `DIAG(normal)` | diagnostics, not extra PASS |
| framework contract (compiled by G01) | **126 checks, 0 failures** | PASS |
| boundary | **3/3**, backend_include/vk_token/native_getter = **0/0/0** | PASS |
| Ninja Release / Ninja Debug / Xcode Debug builds | **exit 0 / 0 / 0**, Xcode `BUILD SUCCEEDED` | PASS |

The p50/near-black/chroma rows use `rt_step_parity.stats`, which calls `engine_display` on the linear PFM;
they are **display-domain**, not linear-HDR metrics despite some historical helper/doc headings. Linear
means, bands and P99.9 are computed separately from raw PFM luma. `summarize.py` recomputes and serializes
all printed gate quantities, including the rows the existing harness does not serialize. No threshold was
changed. Boundary warns that `.rhi-boundary-baseline.json` is missing; no baseline was generated or widened.

### Retractions, failure frames and scope limits

**Retraction of stale view evidence in `docs/pt-reference-views.md`:** its old "corridor is a current
−27.4% sun-less/cache-dominated accuracy gap" and 20%/30% view guards are not current. The same stored
1024-spp hashes now measure **−0.289% corridor / −5.594% balcony** with the existing **±12%** harness gates.
This agrees with the final 002 environment/Smith correction entries. This iteration did **not** perform
those stage ablations again and makes no new causal claim from aggregate image error. The old camera name
is retained as an identifier only. Likewise, the historical label "Step 5 direct only, no GI" is not the
current implementation: M:s5 records both GI and reflection. Those historical readings must not be used to
attribute 003's future measurements.

Failure frames: **none for the accepted image gates or the 10 successful schedule captures**. Initial
`schedule/s0` was a tooling failure: app exit **0**, gpucapture exit **1**, "process crashed or disconnected"
when capturing at the final auto-exit boundary; no trace was produced. Its log/PFM/telemetry are retained,
not counted as success. Capturing earlier at first-still and waiting at the existing arm-settled handshake
completed **10/10** traces without a source patch. No unfinished experiment remains in the source tree.

T001 calibrates documentation for **FR-01 path/suppression provenance** and the **FR-04/FR-05 evidence
identity/platform boundary**; it does not declare those feature requirements or SC-01…SC-04 fully met.
Vulkan and D3D12 were **not run**: the carried Vulkan blocker is KosmicKrisp API 1.3 without
`VK_KHR_ray_query`, and D3D12 has no Windows host. Reference restart, dynamic recovery (including the
unchanged ≤73-frame SC-02 target), controlled material/specular cases and real editor switching remain
with their later tasks. The user's existing code changes and all read-only asset/reference inputs were
preserved. Only plan/evidence/task/view documentation changed; no native API leak, implicit synchronization,
resource-lifetime change, shader ABI/reflection or workaround update was introduced. Generated evidence,
captures and helper binaries remain outside the repository; no commit was made. Checkout bookkeeping:
`specs/003-hybridrt-rendering/` was already untracked, and `/docs/` is ignored by `.gitignore:72`, so
`docs/pt-reference-views.md` is not actually tracked despite its previous wording. That wording was corrected;
no ignore rule or staging state was changed. The pre-existing tracked diff remains byte-identical.

## T002 — Frozen Metal Release baseline (2026-12-09 UTC)

**Measured:** effect harness **`VERDICT: PASS`, exit 0**; **12/12** image gate rows; **9/9** new, finite
1920×1080 PFM captures; **6/6** active reference hashes match the current camera document. All nine captures
are also byte-identical to T001's archived gate frames with the same Release binary. **Decision: freeze this
configuration and complete T002 only.** This is baseline acquisition, not a rendering fix or a product/default
change; no decider consultation was needed. T003 onward remain open.

### Frozen evidence identity

Evidence ID / directory: **`T002_20261209_234616`**, **`/tmp/hybridrt003/T002_20261209_234616/`**.

| artifact | contents |
|---|---|
| `run.txt` | exact commands, exit codes, scope, input-preservation checks and seal time |
| `captures.txt`, `captures.json` | all nine full launch argument lists, cameras, frame/ray budgets, reference spp/vertices/hashes and archived image hashes |
| `metrics.json` | unrounded measurements and domains for all 12 image rows, startup/furnace/contract/boundary/build results, capture freshness and scope limits; status `FROZEN` |
| `harness/` | the existing script's unmodified `run.txt`, `captures.txt`, seven-row `metrics.json`, furnace logs and empty `failures/`; full stdout/stderr is `effect-console.log` |
| `frames/`, `references/` | independent copies of nine current captures and all six active reference PFM files, plus the mirror marker and camera-document snapshot |
| `binaries/Demo.Release`, `binary-hashes.sha256` | the actual 14 MiB Release executable used for the captures, not just a future rebuild path |
| `user-work-before.patch`, `source-overrides/`, `workspace-files-before.*` | dirty tracked patch, pre-existing untracked build inputs, and file identities; clean HEAD alone is not this implementation |
| `assets-before.*`, `reference-hashes.sha256`, `all-reference-inputs-before.sha256` | 53 scene/environment/marker dependencies, six active reference hashes and all 17 files in the read-only reference directory |
| `capture-freshness.json` | each capture's mtime is after this harness invocation started, before archival, and its copied bytes match its recorded SHA-256 |
| `metric-tools/`, `freeze-metrics.py` | archived copies of the existing metric helpers and the evidence-only serializer/recomputation script; no production tool was edited |
| `frozen.sha256` | checksum manifest covering **115** archived files; `frozen-check.log` records a successful verification |

Packet manifest SHA-256:
`f99e435b6d1f218d6cf99d4c01bfad95b838636302eeb4edfea1a72371b90a59`.
Root `metrics.json` SHA-256:
`3e51aef81826dc63258e924957cd8a04a70fc0132df1a5437f2981f3d08951d4`.

Platform: **Metal 4, Apple M3 Ultra (60 GPU cores), arm64, macOS 27.3 (26C5056a), Xcode 27.2 (27B52),
macOS SDK 27.2**. Git HEAD `b86b92e9dff0620fd1a69ed17e583dff1cac87f0` with the existing dirty implementation;
tracked patch SHA-256 `8ed4881d3d36ad75fda018f7f41f4c0011d1448c4cd21467dcc83fa63851b9eb`.
Release executable SHA-256:
`125f0177b9700e7b21f590f4d839c4717b7ff8b5bc9b6a9407e7f70087f96204`.
No `MGIP_*`, `MTL_*`, `METAL_*`, reference-override or Step-2 gate-override environment was active.
No new API/shader-validation matrix or performance measurement is claimed.

### Exact commands

From the worktree root; the archived `run-baseline.sh` sequences these commands and archives shared `/tmp`
outputs before the standalone furnace run can replace them:

```sh
E=/tmp/hybridrt003/T002_20261209_234616
bash "$E/run-baseline.sh"
# Commands executed by that evidence wrapper:
(cd build-macos-xcode26 && ninja -f build-Release.ninja Demo:Release)
(cd build-macos-xcode26 && ninja -f build-Debug.ninja Demo:Debug)
cmake --build projects/build-macos-xcode27 --config Debug --target Demo
RUN_ID=T002_20261209_234616 RUN_DIR="$E/harness" bash tools/rt_effect_regression.sh
bash tools/run_rtgi_furnace.sh all
python3 tools/check_rhi_boundary.py --root .
/tmp/effect_regression/rtf_test
shasum -a 256 -c "$E/reference-hashes.sha256"
shasum -a 256 -c "$E/assets-before.sha256"
shasum -a 256 -c "$E/workspace-files-before.sha256"
# Freeze/recompute from this run's archived PFMs using the archived helper versions:
python3 "$E/freeze-metrics.py"
shasum -a 256 -c "$E/all-reference-inputs-before.sha256"
(cd "$E" && shasum -a 256 -c frozen.sha256)
```

These are this run's exact command paths, not an instruction to overwrite the frozen directory. A new GPU
run must use a new timestamp/output directory. The source harness still writes images to shared
`/tmp/effect_regression/`; none of those shared paths is the frozen baseline. `frames/` and `references/`
are the immutable metric inputs. The helper verifies the original seven JSON rows and serializes the five
additional printed rows; it does not change the harness's measurements or gates.

### Cameras, scenes, lighting and sampling

All captures use `--backend=metal --hidden-window --no-ui --auto-exit --automation=rt-sponza-cloister --ibl`.
Pose **A** is position **(8,6.2,−5.2)**, yaw **168°**, pitch **−5°**. Sponza is the unchanged
`resources/GLTF_Sponza/sponza.gltf` with the permanent white-F0 mirror; the room is the unchanged
`tests/assets/emitter_room/emitter_room.gltf`. All images and references are **1920×1080**.

| captures | pose / scene | warmup / motion / hold | analytic test-light flags | reference budget |
|---|---|---|---|---|
| `sponza_s8` | A / Sponza | 8 / 2 / 300 | `--no-test-lights` | 8192 spp, 8 vertices |
| `sponza_s2`, `sponza_s3` | A / Sponza | 6 / 2 / 200 | `--no-test-lights` | 8192 spp, 8 vertices |
| `room_s4`, `room_s8`, `room_s8ns` | A / room | 6 / 2 / 200 | `--no-test-lights`; `room_s8ns` adds `--no-sharc` | 1024 spp, 8 vertices; `room_s4` also compared to 1024 spp / 4 vertices |
| `lit_s8` | A / Sponza | 8 / 2 / 120 | `--with-test-lights --static-test-lights` (128-light case) | 512 spp, 8 vertices |
| `view_dark` | (8,1.7,−12), yaw 0°, pitch 0° / Sponza | 8 / 2 / 300 | `--no-test-lights` | 1024 spp, 8 vertices |
| `view_balcony` | (0,10,0), yaw 90°, pitch −40° / Sponza | 8 / 2 / 300 | `--no-test-lights` | 1024 spp, 8 vertices |

Current RT source/preset settings are **8 vertices**, trace/denoise scale **1.0**, **4 diffuse rays/px/frame**
and **4 reflection rays/px/frame** where enabled, indirect spatial iterations diffuse/specular **3/2**.
These are source-configured budgets, not a new GPU CBV readback. Temporal/cache histories do not imply a
fixed accumulated RT spp count. The RT automation pose is static, so `motion-frames=2` is not a motion test.
The expected final frame indices (309 / 207 / 129 as applicable) in `captures.json` are derived from the
source timeline, not from per-launch stdout, which the existing harness suppresses.

PT sample budgets are inherited canonical input provenance (32-sample block accumulation), **not new PT
convergence measurements**. No reference was regenerated. In particular, the legacy label `D4, matched 4b`
does not turn the current 8-vertex RT capture into a 4-vertex capture; that row remains a historical reference
comparison, not current matched-depth estimator validation.

Active references, each copied and hash-verified before freezing:

| reference filename | spp / vertices | SHA-256 |
|---|---|---|
| `sponza_cloister_ref8192.pfm` | 8192 / 8 | `0117d273a60122399e449ed7522a14e319b14506822e6760c54b8480e444de6f` |
| `emitter_room_ref1024.pfm` | 1024 / 8 | `22f8895169fbda77eb38c81f87f8ca7f2a839680985cefd6eebc4a6c9d8ec5e3` |
| `emitter_room_ref4b_1024.pfm` | 1024 / 4 | `af1fd577ebf99403accc4644f69d911456b43ad7c5434766e916d2ce19e671b7` |
| `multilight_ref512.pfm` | 512 / 8 | `d4dc183c444fb88933ffddbb2475191e37da8c1739f9b3c00c8eecf5c75105e1` |
| `sponza_dark_corridor_ref1024.pfm` | 1024 / 8 | `8bdb4ea2eb6a21b86dedd0e35f732002ffd9329a9c1576887bbe1976d8fb0967` |
| `sponza_balcony_ref1024.pfm` | 1024 / 8 | `a34d71c3de734d2d6b5f3fba508a8438008a0be2fc5705b7239ceb31f7023215` |

### Frozen measurements and green gates

Display-domain values use the existing `rt_step_parity.stats` → `engine_display`: identical ACES fit and
gamma 2.2 for both inputs, no fitted exposure; near-black is display luma <0.02. Linear HDR statistics use
raw PFM luminance (RGB weights 0.2126/0.7152/0.0722). No gate or spec threshold changed.

| measurement | frozen value | existing gate / result |
|---|---|---|
| Sponza Step 8 display p50 / near-black / chroma | **+1.394% / +0.492 pp / −0.675%** | ±15% / ≤+2 pp / ±15%: PASS |
| Step 2 display gap-to-Step3 / near-black | **+14.718 pp / +10.410 pp** | +10…+19 / ≤13: PASS |
| room display p50: Step 4 / 4b-reference / Step 8 / no-SHaRC | **−1.649 / +7.936 / +0.831 / −0.525%** | all original p50/near-black/chroma rows PASS |
| 128 lights linear mean / P99.9, mirror excluded | **−2.189% / −13.373%** | ≤15% / ≤30% absolute: PASS |
| same 128-light frame, mirror included | **−2.551% / −13.233%** | both also within SC-03's numeric limits; not full SC-03 estimator acceptance |
| linear regions: vault / mirror / floor | **+3.610 / +3.369 / −0.784%** | ±15% each: PASS |
| mirror-only mean | **+3.369%** | ±15%: PASS |
| mirror detail diagnostic | **0.15004 vs reference 0.15684** | diagnostic only, no threshold or stage attribution |
| room cache-on/off display-p50 diagnostic | **+1.363%** | −1…+4: PASS; no new causal claim |
| balcony linear mean; top / middle / bottom | **−5.594%; −6.929 / −6.866 / −2.934%** | ±12% each: PASS |
| corridor linear mean; top / middle / bottom | **−0.289%; −0.093 / −0.366 / −0.420%** | ±12% each: PASS |
| default-startup scene guard | no URI escapes; scene/first-frame log evidence present | PASS |
| `bash tools/rt_effect_regression.sh` aggregate | **`VERDICT: PASS`, exit 0** | PASS |
| standalone furnace | **4 PASS**: miss meanE **3.13580**, hit **3.14062**, refwhite **3.14159**, tint G/R=B/R **0.25000** | PASS |
| furnace diagnostic modes | hitgray meanE **0.39720**, `DIAG-OK`; normal **0.21286**, `DIAG(normal)` | two diagnostics, not two extra PASS |
| framework contract | **126 checks, 0 failures**, exit 0 | PASS |
| boundary | **3/3**, backend_include/vk_token/native_getter **0/0/0** | PASS; missing-baseline warning retained, no baseline generated |
| Ninja Release / Ninja Debug / Xcode Debug | **exit 0 / 0 / 0** | PASS; Xcode `BUILD SUCCEEDED` |
| immutable inputs and existing work | **6/6** active references, **17/17** reference-directory inputs, **53/53** asset dependencies, **644/644** non-task workspace files unchanged | PASS |
| archived packet checksum verification | **115/115** listed artifact files verified, exit 0 | PASS |

Furnace is a **Ninja Debug** guard, not a Release image measurement: camera A; miss/hit/hitgray/normal frame
budgets 8/8/12; Reference white/tinted request 8 spp and budgets 4/1/10. Its raw mode logs and separate Debug
binary hash are archived. The nine Release PFM hashes equal T001's nine gate-frame hashes **9/9**; this
establishes cross-run file identity only, not a variance estimate, motion recovery or editor-switch stability.

### Provenance correction, failures and scope

**Reference metadata correction:** `captures/pt_reference/sponza_cloister_ref8192.txt` still names obsolete
hash `dc54ab73…`, and `sponza_extra_views.txt` still describes the old 512-spp view files. Those sidecars are
not current reference identities and were **not** used to freeze this baseline. The six actual PFM hashes
above agree with `docs/pt-reference-views.md` and T001. The read-only sidecars/assets/references were not
edited. T001's view retraction remains in force; no new GI, cache, reflection or denoiser cause is inferred
from these aggregate differences.

Failure frames: **none**. There was no missing capture, failed image row, retry, source experiment or relaxed
criterion in this iteration. All nine images were newly written and archived before shared outputs could be
reused. No rendering-stage ablation was performed. The historical **147-frame** light-off result was **not
re-measured** by T002; SC-02's **≤73-frame** target remains unchanged and unverified here.

Scope: this delivers **FR-04 reproducible baseline identity/domain/budget evidence** and the **Metal column
of FR-05's baseline record**, not full SC-01…SC-04 completion. T003 signal validity, T004 controlled failures,
T005 static acceptance, T006 editor switching/resize, T007 reference restart and later dynamic/specular work
remain separate unchecked tasks. Vulkan was **not run** (carried blocker: KosmicKrisp API 1.3 without
`VK_KHR_ray_query`); D3D12 was **not run** (no Windows host). Metal results are not inferred for either.

Only `tasks.md` and this log were edited. The pre-existing tracked diff and index remain byte-identical;
non-task untracked sources, the resource-submodule status and all read-only inputs were preserved. No native
API, implicit synchronization, object lifetime, shader ABI/reflection, workaround or README behavior changed.
No ignore/staging policy was changed and no commit was made. No generated artifacts were staged or
committed; the required builds only updated their ignored build outputs. The task's frozen packet, helpers,
binary snapshot and captures remain under `/tmp/hybridrt003/`.

## T003 — Signal units, extents and valid domains; diagnostic corrections (2026-12-09 UTC)

**Measurements first:** the corrected indirect split has **0 code-value error on 534,110 metallic-mask
interior pixels**, at full and explicit half trace resolution. The pre-quantization composition test has
**0 failing RGB channels out of 6,220,800**, maximum **1 FP16 ULP** at the unchanged **2 ULP + 1e-6** bound.
Both tested FinalColor readbacks match their HDR-derived ACES/gamma output with **0 code-value error**.
The final effect harness prints **`VERDICT: PASS`**, and its nine PFMs are **9/9 byte-identical to T002**.
**Decision: complete T003 only.** No production lighting, Q32 setting, ray budget, reference or spec threshold
was changed. No product/default decision required a decider consultation.

### Changes and evidence identity

Evidence ID / root: **`T003_20261210_000849`**, **`/tmp/hybridrt003/T003_20261210_000849/`**. The timestamp in
the directory is local time; log timestamps also record UTC. Root `run.txt`, `captures.txt`, `metrics.json`
index the commands, camera/sample/reference identities and all asserted values. Each render sub-run has its
own triplet; unmodified app telemetry is retained as `telemetry.json` when audit fields are added to its
`metrics.json`. Original failed observations are not replaced by passing captures.

- **T003-S**: source/channel audit, updated `contracts/signals.md` and `plan.md`; original target shaders are
  in `originals/`. `tools/check_rt_signal_contract.py` adds **5 device-free source guards**, not GPU proof.
- **T003-C:before24 / after24 / half24 / final24**: `cases/<name>/frame.gputrace`, exported atlas/G-buffer
  PNGs, binding inventories and camera/transient-buffer readbacks. `before24` is the unmodified diagnostic;
  `after24`/`half24` are the first correction; `final24` was rebuilt/recaptured after both shader changes.
- **T003-C:inactive17 / outside14 / room24**: availability, clear-sky domain and room binding captures.
- **T003-P**: `pfm/<case>/frame.pfm`, output screenshots and exact frame-dump logs; twelve matched-argument
  raw/term/furnace runs. `prequant-analysis.json` retains the strict sum result.
- **T003-G0 / G1 / G2**: `prerequisites/`, `final-gates/` (after the mode-24 correction) and **`end-gates/`**
  (after both shader changes). All three required gate sweeps passed. Their nine images are archived per run.
- `coordinate-precision-probe.json`, `metal-mask-native-fp32.json`, `trace-cbv-probes.json`,
  `trace-debug-push.json`, `extra-lattice-probe.json` and the retained failed verifier record acquisition
  assumptions and retractions, not extra image-quality approvals.

Host: **Apple M3 Ultra, Metal 4, arm64, macOS 27.3 (26C5056a), Xcode 27.2 (27B52), SDK 27.2**.
Initial Release SHA-256 `125f0177b9700e7b21f590f4d839c4717b7ff8b5bc9b6a9407e7f70087f96204`.
Final Release SHA-256 **`3992eb2f6d89902ca8f58589a283085ab300b9400ad88309adb0088f16a85af3`**.
The current implementation is still HEAD `b86b92e` plus the preserved dirty user implementation and this
minimal diagnostic patch, not clean HEAD. No performance or newly enabled API/shader-validation matrix is claimed.

### Exact commands and acquisition conditions

From the worktree root (full argv/environment and gpucapture/gpudebug commands are in each sub-run's
`run.txt`; wrappers and recomputation scripts are preserved in the evidence directory):

```sh
E=/tmp/hybridrt003/T003_20261210_000849
bash "$E/prerequisites/run-prerequisites.sh"
python3 "$E/audit-capture.py" before24
# After the mode-24 patch:
(cd build-macos-xcode26 && ninja -f build-Release.ninja Demo:Release)
# audit-capture.py invoked for after24, half24, inactive17, outside14, room24
python3 "$E/audit-pfm.py"
bash "$E/final-gates/run-final.sh"
# After adding the pre-Q readback aliases:
(cd build-macos-xcode26 && ninja -f build-Release.ninja Demo:Release)
python3 "$E/audit-prequant.py"
python3 "$E/audit-capture.py" final24
bash "$E/end-gates/run-end.sh"
python3 tools/check_rt_signal_contract.py --root .
python3 tools/check_rt_signal_contract.py --root "$E/source-guard-negative" # expected exit 1
python3 "$E/verify-acceptance.py"
```

Each gate wrapper runs the requested **Ninja Release** and **Xcode Debug** builds, also rebuilding Ninja Debug
for the furnace, then `bash tools/rt_effect_regression.sh` (without `--no-build`), standalone
`bash tools/run_rtgi_furnace.sh all`, `python3 tools/check_rhi_boundary.py --root .` and the freshly compiled
framework contract executable. The active six reference hashes remain those in T002 and the camera document;
every run records them, and all **17** read-only reference-directory files and **53** scene/environment/marker
dependencies hash-identically before and after T003. Sponza, the white mirror and references were never edited.

Capture pose A is **(8,6.2,−5.2), yaw 168°, pitch −5°**, unchanged Sponza, 128 static test lights, IBL on.
`outside14` uses **(8,1.7,−12), yaw/pitch 0°**, no test lights; `room24` uses the unchanged emitter-room asset,
pose A, no test lights. Audit captures use `--no-post --pt-debug-window`, numeric modes duplicated into all
four panes, **1920×1080**, warmup/motion/hold **8/2/24**. The atlas is Quad/FiveWay layout **4**, exposure **1**;
`half24` alone sets `MGIP_RTGI_SCALE=0.5`. `inactive17` requests Step 0 with no PT accumulator.

Capture is armed at the existing **first-still pre-render boundary 10** and held at arm-settled until trace
download finishes. Actual RTGI CBV readbacks identify **sample frame counter 13**, **8 vertices**, **4/4
unified diffuse/specular rays**, correct camera and full/half extents. These counters are not silently equated
to automation-frame numbers. Final run dumps are frame **33**. The separate numeric PFM/screenshot tests use
**`--dump-at-frame=11`**, with written-frame markers confirming **automation frame 11**; no HDR equality
between a capture visualization PNG and those separate PFMs is assumed.

The unit furnace uses split **Step 3** (`MGIP_RTGI_FURNACE=hit`, raw view 1); independent ReferencePT white
requests **8 spp**, sufficient for the analytic constant. This is not a new noisy-scene reference, nor a new
independent unified-kernel furnace identity claim. Normal/pre-Q room tests use Step 8, **8 vertices, 4+4 rays**.

### Source semantics and actual GPU wiring

The original contract's unqualified “diffuse input is irradiance” was too broad. **Indirect diffuse is E**;
**direct demodulated diffuse is E/π**. Live composition multiplies the former by its primary diffuse material
and `/π`, but the latter by `kD_dir * baseColor` **without another `/π`**. Traced specular already carries
its primary BRDF weight and composes with unit weight. Cache values are vertex Lo, not primary-surface E.

The new contract records channel and alpha meanings separately. In particular, unified diffuse raw alpha
is **1/0**, not hit distance; split diffuse alpha can be distance, raw reflection alpha is distance/negative
untraced, and reconstructed alpha becomes history length only when temporal reconstruction actually ran.
`MGIP_RTGI_DEBUG=6` cannot be used as a physical diffuse-distance measurement on unified Steps 6–8. The
existing guide heuristic was not changed. PNG exports are RGB visualizations, not raw alpha readbacks.

| captured role | full / explicit half trace run | format and validity notes |
|---|---|---|
| G-buffer 0 / 1 / 2 | **1920×1080 / 1920×1080** | RGBA8 / RGBA16F / RG11B10F; roughness, normal/metal/AO and emission remain distinct |
| depth / velocity | **1920×1080 / 1920×1080** | Depth32F / RG16F; device depth and UV motion, not meters or pixel velocity |
| previous depth / normal guides | **1920×1080 / 1920×1080** | R32F / RG16F; captured same guide identities feed the signal reconstructions |
| indirect diffuse and specular raw/history/resolved | **1920×1080 / 960×540** | RGBA16F; every consumer uses its input/request extent |
| direct raw/history/resolved | **1920×1080 / 1920×1080** | RGBA16F; not downscaled with indirect tracing |
| reconstruction scratch allocation | **1920×1080 in both** | half-size requests write/read only their dispatch-valid subrect; allocation is not a validity mask |
| scene HDR / FinalColor / debug atlas | **1920×1080 in both** | RGBA16F / BGRA8 / RGBA8; atlas pane UV remapping is not a native-resolution crop |

The captured temporal/spatial consumers identify the raw/guide/history/resolved resources; the same resolved
IDs reach the lighting fragment inputs. The lighting HDR attachment and FinalColor HDR input match; the
FinalColor output/present chain is recorded in `attachment-chain.txt`. MSC writer semantics/register layouts
are checked against source; this is not a claim that every MSC descriptor byte was independently decoded.
The editor source selects its normal output texture or PTDebugQuad route, while the actual numeric display
check here uses hidden-window output readback. Interactive switches, resize and dynamic surface history
validity are still T006/T007/T009, not inferred from these static captures.

### Numeric results and bounded diagnostic patches

| test | measured result | decision |
|---|---|---|
| original mode 24, matched FP32 metallic-mask interior | **534,110/534,110** pixels differ from specular-only Turbo(1), max **204** RGB code values | original diagnostic fails the unit test |
| rebuilt final mode 24, same mask definition | **0/534,110** failing pixels, max **0** code values | PASS at unchanged ≤1-code bound |
| explicit half trace mode 24 | **0/534,110** failing pixels, max **0** | PASS; actual indirect extent 960×540 |
| inactive Reference diagnostic | **2,073,600** pixels match the two declared stripe colors, max **0** code error | PASS; fallback bindings are not interpreted as reference lighting |
| outside-view raw diffuse clear-sky domain | **1,131,980** mapped sky pixels (**54.5901%**), **0** nonzero RGB pixels | PASS at zero RGB tolerance |
| raw split-furnace E / Reference Lo | all **2,073,600** pixels: E **3.140625**, Lo **1.0**; E/(πLo) **0.9996919** (E error **−0.030801%**) | PASS at existing ±1% unit identity |
| old post-Q full vs isolated 9+10, frame 11 | **5,453,685/6,220,800** channels fail 2 ULP+1e-6; max **0.015625**, **42.5 ULP** | failed expectation retained, not widened |
| Q-bypassed 11 vs 12+13, same scene/frame/budget | **0/6,220,800** failures; max **0.000213623**, **1 ULP** | PASS at the original **2 FP16 ULP +1e-6** bound |
| FinalColor vs ACES+gamma of matching default and pre-Q HDR | **0** max RGB code error, **0** channels outside ≤1 code in either test | PASS; `.bmp`-named readback files are actually PNG-encoded, decoded by file format |
| source guards / original-source negative control | **5/5 PASS** on new source; old mode-24 fixture **3/5**, expected **exit 1** | guard detects the original defect; not a substitute for GPU evidence |
| required gate sweeps after rebuilds | all **3 sweeps PASS**; final aggregate **`VERDICT: PASS`** | end green |
| final standalone furnace / boundary / framework | **4 PASS + 2 diagnostics / 3 of 3 / 126 checks, 0 failures** | PASS |
| final Ninja Release / Ninja Debug / Xcode Debug | **exit 0 / 0 / 0** | PASS |
| final regression image hashes | **9/9** identical to both initial T003 and frozen T002 images | no observed default-image change in the gate workload |

Mode 24 now applies the live diffuse material term `kD_ind * baseColor / π * materialAO` to E before comparing
its Lo share with traced, already weighted specular Lo. It preserves inactive stripes, RT depth validity and
untraced-gray distinction. It is a **pre-Q, post-material diagnostic**, not an estimator correction or a
per-pixel inverse of FinalColor: pane/point resampling differs from final lighting's sampling, and it excludes
the untraced fallback and direct light.

The second finding was an omitted stage: `fragmentHdrMain` applies per-channel
`Q32(x)=exp2(floor(log2(max(x,2^-24))*32+0.375)/32)` after composition. Its ideal adjacent step is about
**2.19%**, so separately quantized terms are not additive. The controlled ablation adds only
**`MGIP_RTGI_DEBUG=11/12/13`** for full/direct+emission/indirect **before Q32**, using the existing debug
uniform with no new bindings. Default rendering and old 9/10 retain Q32. This is why the unchanged FP16
composition test can now be measured at the correct stage; no production quantizer or image gate was removed.

### Retractions, failed probes and remaining scope

- **Retract the historical mode-24 energy/legend reading** in 002's path-continuation discussion: its old
  raw E vs weighted-Lo ratio was not an energy fraction, and the “blue means specular” interpretation was
  reversed. Turbo(0) is indigo/diffuse; Turbo(1) is red/specular. T003 fixes only this diagnostic; it does not
  establish a production specular excess, close the 1.45× clue, or re-attribute the PT error.
- **Correct the incomplete T001 pipeline map / initial additivity assumption:** real-time “linear HDR”
  describes a linear-color-space value **after stability discretization**, not an unquantized estimator.
  Old 9/10 dumps cannot support a FP16-only sum test. The raw failed frame-11 PFMs remain in `pfm/room_*`;
  the new pre-Q test passes without widening its bound. ReferencePT's late copy bypasses the real-time Q32.
- **Acquisition precision correction:** the preliminary **534,306** mask count and **8** apparent sky-edge
  candidates used double/exact-scaled CPU coordinates. Holding images fixed and switching only the CPU UV
  model to matched **FP32 reciprocal-multiply** gives **534,110** metal-interior samples and **0** sky
  candidates on the full un-eroded sky mask. All arithmetic variants and coordinates are retained. This is
  not a shader pixel patch, exclusion of bad frames, or a cache-leak diagnosis; the color-error conclusions
  are unchanged. The additional eroded-sky result also records 0 errors but is not used to hide the border.
- A probe initially attempted PNG alpha extraction; gpudebug exports **RGB only**. A separate clipped-HDR
  PNG/PFM comparison also did not match (max **109** codes); it is **not a raw-HDR comparison** and was not
  used as unit or renderer-error evidence. Capture counters and separate PFM automation frames are kept
  distinct. HDR numeric tests use the original float PFMs; alpha semantics use source/format evidence.
- An **extra, non-declared ideal-grid probe** assumed ideal Q32 outputs would all be within a half-FP16-ULP
  grid bound (**0.0226421** in log-grid coordinates). Only **65.3575%** met it; max distance was
  **0.0335150**. That assumption is withdrawn, not widened. `verify-signals.py` and its **exit-1** log remain
  unchanged; `extra-lattice-probe.json` records the failure. No Metal rounding-stage cause or workaround is
  claimed. `verify-acceptance.py` checks the original declared ULP/code/furnace criteria and records this
  auxiliary failure descriptively; it does not relax any of them.

Failure frames are explicitly retained: original `cases/before24/atlas.png` and its trace (RTGI counter 13),
and `pfm/room_full`, `room_direct`, `room_indirect` frame **11** for the invalid post-Q additivity expectation.
There are **no failing required image gates or declared final acceptance checks** after the corrections.
All experiments are finished (including the falsified auxiliary assumptions); no temporary source experiment
remains. The uniform-stage branch and source guards were rebuilt/re-captured and verified, not just proposed.

This completes the T003 **unit/domain/binding/extent audit and diagnostic correctness work**, not all FR-01…
FR-05 or SC-01…SC-04. Raw guide alpha is not universally a physical hit distance, camera-only velocity does
not establish animated-geometry motion, and dynamic history/revisions remain separate work. SC-02's
**≤73-frame** target is unchanged and was not measured. No new scene-error, temporal-response, performance,
Vulkan or D3D12 conclusion is inferred. Vulkan remains unrun with the carried no-ray-query KosmicKrisp 1.3
blocker; D3D12 remains unrun without a Windows host.

Only the two diagnostic shader files, the new source guard and the task/contract/plan/evidence documents
changed. User changes outside those two shader targets, the index, **640 non-target original files**, resource
submodule state, all reference files and all asset dependencies were preserved. Shader binding/reflection
ABI and public RHI are unchanged; no native API escape, hidden synchronization, early release, new resource
reuse, workaround or production fallback was introduced. No commit or staging was done. Captures, probe
fixtures, raw binaries/readbacks and generated task evidence stay under `/tmp/hybridrt003/`; only the reusable
source guard is new repository source.

## T004 — Missing/mismatched reference failure paths and isolated evidence (2026-12-09 UTC)

**Measured:** missing-reference preflight exits **1**, now with **3/3** core artifacts (old tool: **1/3**).
The real Metal camera-mismatch run exits **1**: balcony linear mean **+12.5061%**, bands
**+82.5554 / −66.2178 / +19.5074%**, against the **unchanged ±12%** gate. Its failure PFM is byte-equal to
its own capture. A later independent normal run leaves all **37** failed-run files unchanged, passes
**12/12** image rows and prints **`VERDICT: PASS`**, exit **0**. **Decision: complete T004 only.** This is a
tool failure/evidence-contract correction, not a renderer change or a new product/default choice; no decider
consultation was required. No gate, spec threshold, scene, material or reference was changed.

### Scope and evidence identity

Evidence ID / root: **`T004_20261210_014030`**, **`/tmp/hybridrt003/T004_20261210_014030/`**. Directory timestamps
are local; UTC is recorded in logs. Root `run.txt`, `captures.txt`, `metrics.json`, `summary.txt` and
`verify-task.py` index and recompute the asserted values.

| evidence | result / contents |
|---|---|
| `before_missing/` | original tool: preflight exit 1; wrapper records which raw artifacts were absent; raw `harness/` is preserved |
| `baseline/` | unchanged-tool real Metal baseline and all required build/furnace/boundary/contract gates PASS before modifying the harness |
| `after_missing/` | new tool: exit 1, phase `reference-preflight`, explicit missing path, zero captures; complete raw triplet |
| `mismatch/harness/` | actual Demo/Metal captures, original-threshold metric failure, 12-row JSON, logs and failed image |
| `mismatch/before-normal-hashes.json` | all 37 failed-run files hashed before the normal run; all still match afterward |
| `normal/harness/` | actual no-override Metal run, private frames/logs/status, final PASS; images **9/9** identical to mismatch inputs and frozen T002 |
| `normal/build-*.log`, `.rc` | explicit Ninja Release, Ninja Debug and Xcode Debug builds, all exit 0 |
| `furnace/`, `boundary.log`, `signal-contract.log` | independent final guards and their raw output |
| `tool-tests-expanded/` | **13/13 CPU-only synthetic contract tests**, zero failures/errors; not backend runtime results |
| `metric-semantics-check.json` | original/new gate and ROI AST expressions match; all nine renderer capture invocations match |
| `originals/`, draft-test logs | original tool and the retained draft fixture failure/correction, not overwritten historical evidence |

Host: **Metal 4, Apple M3 Ultra (60 cores), arm64, macOS 27.3 (26C5056a), Xcode 27.2 (27B52), SDK 27.2**.
The actual Release binary remains
**`3992eb2f6d89902ca8f58589a283085ab300b9400ad88309adb0088f16a85af3`** (unchanged from T003).
No new backend validation layer or performance result is claimed.

### Exact commands, camera and sampling

From the worktree root; full commands and overrides are also in the child `run.txt` / `captures.txt` files:

```sh
E=/tmp/hybridrt003/T004_20261210_014030
# Before source changes:
RUN_ID=T004_before_missing RUN_DIR="$E/before_missing/harness" \
  REF_DARK_OVERRIDE="$E/before_missing/absent.pfm" bash tools/rt_effect_regression.sh --no-build
bash "$E/baseline/run-baseline.sh"
# After the bounded tooling patch:
python3 tools/test_rt_effect_regression.py --out "$E/tool-tests-expanded"
RUN_ID=T004_after_missing RUN_DIR="$E/after_missing/harness" \
  REF_DARK_OVERRIDE="$E/after_missing/absent.pfm" bash tools/rt_effect_regression.sh --no-build
RUN_ID=T004_mismatch RUN_DIR="$E/mismatch/harness" \
  REF_BALCONY_OVERRIDE=captures/pt_reference/sponza_dark_corridor_ref1024.pfm \
  bash tools/rt_effect_regression.sh --no-build
(cd build-macos-xcode26 && ninja -f build-Release.ninja Demo:Release)
(cd build-macos-xcode26 && ninja -f build-Debug.ninja Demo:Debug)
cmake --build projects/build-macos-xcode27 --config Debug --target Demo
RUN_ID=T004_normal RUN_DIR="$E/normal/harness" bash tools/rt_effect_regression.sh
bash tools/run_rtgi_furnace.sh all
python3 tools/check_rhi_boundary.py --root .
python3 tools/check_rt_signal_contract.py --root .
python3 "$E/verify-task.py"
```

The existing directories are historical evidence, not destinations to reuse. Reproduction must choose new
output names. Missing-path and controlled-mismatch commands intentionally return nonzero; neither was
relabelled PASS. `run-live-tests.sh` sequences the real mismatch followed by the fresh normal run and final
guards. No `DEMO_OVERRIDE` was used for either real Metal run; only isolated CPU fault fixtures use it.

Cameras/scene/budgets are unchanged from T002/T003: **1920×1080**, Sponza A **(8,6.2,−5.2), yaw 168°, pitch
−5°**, room at A, corridor **(8,1.7,−12), yaw/pitch 0°**, balcony **(0,10,0), yaw 90°, pitch −40°**. All nine
captures use Metal, hidden window, no UI, IBL. Cloister Step 8 / extra views use **8/2/300** frames; Steps
2/3 / room variants **6/2/200**; 128 static lights **8/2/120**. Capture logs now retain written-frame markers:
**309 / 207 / 129** respectively. The RT camera mode is static; these are not motion/switch tests.

Current source profile is **8 vertices, scale 1.0, 4 diffuse + 4 reflection rays/px/frame** where enabled.
References remain cloister **8192 spp**, room **1024 spp at 8b and historical 4b**, multilight **512 spp**,
extra views **1024 spp**. No PT reference was regenerated or convergence re-certified. All actual reference
paths/hashes/budgets are recorded, including the intentional balcony→corridor substitution. That substitution
changes only the reference input to the comparison: **all nine renderer outputs match the later normal
run byte-for-byte**. Missing preflight renders nothing and correctly has no failure image to invent.

### Tool changes and measured failure behavior

- Every accepted run directory is claimed atomically, must be new and receives the three core artifacts
  before preflight. Handled exits finalize phase, error, image status, external-gate status and exit code.
  Reusing a directory is rejected **before a new run starts** and preserves its prior bytes.
- Frames, status, startup/compile/per-capture logs and the contract executable now belong to that run.
  New runs do **not** read old shared `/tmp/effect_regression/*.pfm` or shared status as evidence.
- Capture success requires **both app exit 0 and a nonempty frame at its new private path**. A nonzero exit
  remains failure even if it emitted an image. A capture with no image does not borrow one from another run.
- All 12 image rows are serialized. Failed images/pairs are registered beside their metric calculation,
  avoiding the old whitespace-split label loop; preservation errors are not swallowed. Malformed,
  non-finite or resolution-mismatched image/reference inputs return a calculation/input failure.
- External-gate exit codes are checked as well as their expected pass counts. Existing metric expressions,
  ROI bounds, defaults and all nine renderer capture argument lists are unchanged (AST/text check stored).
- `DEMO_OVERRIDE` is explicit alternate-executable selection needed for bounded capture-failure tests
  without replacing the real Demo. It is not a renderer fallback; synthetic tests are labelled CPU-only.

| run / check | measured | result |
|---|---|---|
| original missing reference | exit **1**; raw `run.txt` yes, `captures.txt` / `metrics.json` absent | original evidence-contract gap observed |
| corrected missing reference | exit **1**, status FAIL, phase `reference-preflight`, **3/3 artifacts**, **0 captures** | expected rejection |
| actual wrong-camera reference | **1/12** failed image rows (balcony), exit **1**, status FAIL | expected rejection at unchanged ±12% |
| failed image | **24,883,218 bytes**, SHA-256 **`f65ea06bddf56382463b157cd334a638fc344b7d62bedfbde2d0fd5d65fc9f18`** | matches this failed run's own `frames/view_balcony.pfm` |
| failed-run isolation after normal run | **37/37** file hashes unchanged | PASS |
| final normal | **12/12** rows PASS, exit **0**, `VERDICT: PASS`, no failure images | PASS |
| final normal vs frozen T002 | **9/9** PFM hashes identical | no observed rendering change in the gate workload |
| CPU-only contract suite | **13 tests, 0 failures, 0 errors** | PASS, not backend evidence |
| CPU app exits 37 with a frame | harness exits **2**, app exit retained, emitted frame preserved | expected rejection |
| CPU app exits 0 without a frame | harness exits **2**, no stale image reused | expected rejection |
| CPU existing directory | nonzero **2**, previous evidence unchanged | expected pre-run rejection |
| final standalone furnace | **4 PASS**, hitgray `DIAG-OK`, normal `DIAG(normal)` | PASS plus two diagnostics |
| final boundary / framework / signal source guard | **3/3 / 126 checks, 0 failures / 5/5** | PASS |
| final Ninja Release / Ninja Debug / Xcode Debug | **exit 0 / 0 / 0** | PASS |

The wrong-reference bands are linear HDR luminance; p50/near-black/chroma rows remain display-domain as
specified earlier. The final frame identity implies the existing normal values are unchanged: Step 8 p50
**+1.394%**, near-black **+0.492 pp**, 128-light mean/P99.9 **−2.189/−13.373%**, balcony/corridor
**−5.594/−0.289%**. This does not establish an unbiased estimator or stage cause.

### Retractions, failures and scope limits

**Retract the old unqualified “every run has a complete evidence triplet” claim** for the original harness:
T004 directly measures only **1/3** files on missing-reference preflight. Likewise the old capture-failure
claim was not robust as written: source checked shared-file existence but ignored the app exit, so stale
outputs could not be excluded. No unmeasured old false-PASS backend run is fabricated here; the corrected
paths are exercised explicitly with the CPU fault suite and real missing/mismatched reference inputs.
The original per-run wrappers in T001–T003 still retain their own archived evidence; this retraction does
not change those measured image/gate values.

The first **draft CPU fixture** suite had **1 failure / 11 tests**: its synthetic PFM writer used top-down
rows, so the intended mirror ROI landed in a different vertical region. The test-owned writer was corrected
to PFM bottom-up storage; original log/fixtures remain under `draft-tool-tests/`. No metric or threshold was
changed to resolve it. The installed expanded suite is **13/13**, with tests for all metric-frame preservation
paths plus non-finite/resolution rejection. These synthetic arrays/executables never count as Metal images.

Failure frames: the real controlled mismatch's **frame 309** is
`mismatch/harness/failures/view_balcony.pfm`, with full run args and the intentionally wrong reference next
to it. All failed-input/capture fixtures and their expected exit codes are retained separately. The corrected
missing-reference run has **no frame**, by design. The final normal run has **no failed frames**. All
experiments are finished; no diagnostic renderer/shader experiment was introduced or left in the tree.

T004 validates the **SC-01 regression-failure clause** and **FR-04 traceable tool evidence**, not full SC-01
static/editor acceptance. Recorded hashes do not automatically certify arbitrary statistically similar
reference overrides as camera/scene matches; only the explicit tested wrong-camera path is claimed.
T005 onward remain unchecked. SC-02's **≤73-frame** target is unchanged and unmeasured. No rendering,
synchronization, performance or backend-parity conclusion is inferred. Metal is the only real runtime used;
Vulkan remains unrun with the carried KosmicKrisp 1.3/no-ray-query blocker; D3D12 remains unrun without Windows.

Only the harness, new CPU contract test and task/quickstart/evidence documents changed. Public RHI, backend
lowering, renderer, shader ABI/reflection, editor, assets and material inputs are unchanged. No native escape,
hidden sync, early release or resource reuse was introduced; no README/workaround update is needed beyond
the tool execution protocol documented in quickstart. Existing unrelated user files, tracked diff/index,
resource state, **643 protected original files**, all **53 asset / 17 reference-directory** input hashes and
T002's **115 frozen artifacts** were preserved (`workspace-preservation.json`, `verify-workspace.py`). No
commit, staging or generated source artifacts were added. Evidence captures, fixtures, logs and contract
binaries stay under `/tmp/hybridrt003/`; normal Demo build outputs remain in the existing build trees.

## T005 — Four-view and emitter-room static acceptance (2026-12-09 UTC)

**Measurements first:** fresh Metal Release captures pass **12/12 original image rows**, independently
recomputed as **32/32 scalar criteria**. Cloister linear vault/mirror/floor errors are
**+3.61017 / +3.36869 / −0.78413%**; balcony/corridor full means are **−5.59425 / −0.28915%**, with all six
existing horizontal-band checks inside **±12%**. Room Step 8 display p50 is **+0.83079%**, near-black
**+0.00000 pp**, chroma **+1.07199%**. All nine new PFMs match both T002 and T004 byte-for-byte.
**Decision: complete T005 only, i.e. SC-01's static clause.** T006's editor switches/camera/resize and
T007's reference restart remain unchecked. No renderer, shader, RHI, resource, reference, budget or numerical
threshold was changed. No product/default choice needed a decider invocation.

### Evidence identity, commands and scope

Evidence ID / root: **`T005_20261210_022855`**, **`/tmp/hybridrt003/T005_20261210_022855/`**. Directory stamp is
local; run logs record UTC. Root `run.txt`, `captures.txt`, `metrics.json` and `summary.txt` index the run.

| artifact | role |
|---|---|
| `acceptance.txt` | predeclared unchanged-profile gates and diagnostic-only region scope, written before fresh captures |
| `harness/` | this run's real Metal images, full capture logs/cameras/frame markers, reference hashes, original 12-row metrics and final status |
| `effect-console.log`, `effect.rc` | final **`VERDICT: PASS`, exit 0** |
| `static-analysis/metrics.json`, `captures.json` | independent full-frame/ROI numbers, domains/bounds, all 32 scalar checks, actual logged cameras/frames and reference budgets |
| `static-analysis/static-contact-sheet.png` | four views, PT / realtime / abs(display difference)×8, identical display mapping; visual diagnostic, not metric input |
| `analyze-static.py` | evidence-only recomputation using existing `load_pfm`, `stats`, `engine_display`; does not launch a GPU app |
| `reference-statistics.json` | current hash-verified reference means, P99.9 and bands, used to correct stale descriptive documentation |
| `capture-freshness.json` | 9/9 mtimes after run start plus actual written markers and content hashes |
| `build-*.log`, `.rc`, `furnace/`, `boundary.log`, `signal-contract.log` | explicit build and standalone final-guard evidence |
| `cpu-tool-contract/` | **13/13 CPU-only** T004 tooling tests; not Metal/Vulkan/D3D12 runtime evidence |
| `workspace-preservation.json`, `verify-evidence.py` | recomputable gate/input/source checks; 646 protected files, read-only dependencies and frozen T002 identity |
| `originals/`, `analyzer-selfcheck/` | original edited documents/harness; CPU analyzer self-check on **historical T004** inputs, not counted as new T005 capture evidence |

Host checked this iteration: **Apple M3 Ultra, 60 GPU cores, Metal 4, arm64, macOS 27.3 (26C5056a), Xcode
27.2 (27B52), SDK 27.2**. Actual Release executable SHA-256 for this iteration is
**`3d3d23d2408ecfe92bbcfb63f67608ad3436f4d1aaa0bc39610033d580dae589`**, verified before/after build and in
`harness/run.txt`; a copy is archived in `binaries/`. This is **not** T003/T004's historical `3992eb2f…` binary.
Equal image hashes do not imply equal executable identity, and no cause for the binary difference is inferred.
HEAD remains `b86b92e` plus the preserved dirty implementation, not a reproducible clean-HEAD renderer. The
inherited diagnostic/reference/
band/binary override environment was **empty** (`inherited-diagnostic-env.json`). No new Metal API/shader
validation matrix, GPU trace or performance measurement is claimed.

Exact commands, from the worktree root; wrappers and per-capture full argv are archived:

```sh
E=/tmp/hybridrt003/T005_20261210_022855
bash "$E/run-gates.sh"
# That wrapper executes:
(cd build-macos-xcode26 && ninja -f build-Release.ninja Demo:Release)
(cd build-macos-xcode26 && ninja -f build-Debug.ninja Demo:Debug)
cmake --build projects/build-macos-xcode27 --config Debug --target Demo
RUN_ID=T005_20261210_022855_static RUN_DIR="$E/harness" bash tools/rt_effect_regression.sh
bash tools/run_rtgi_furnace.sh all
python3 tools/check_rhi_boundary.py --root .
python3 tools/check_rt_signal_contract.py --root .
python3 tools/test_rt_effect_regression.py --out "$E/cpu-tool-contract"
# Independent recomputation from this run, then complete evidence/input validation:
python3 "$E/analyze-static.py"
python3 "$E/verify-evidence.py"
git diff --check
```

These paths are sealed evidence, not output directories to reuse. A new run must choose fresh `RUN_DIR`
and analyzer output names; the analyzer supports `--run-dir <new harness> --out <new analysis directory>`.
Its preliminary self-check used `--run-dir /tmp/hybridrt003/T004_20261210_014030/normal/harness --out
<E>/analyzer-selfcheck`; only `static-analysis/` reads the nine **new T005** images. `verify-evidence.py`
asserts real capture success/freshness/camera/frame/step before accepting those images. The framework contract
is compiled directly by the existing harness (**126/0**); no CTest or missing-source test-target result is
invented for this checkout.

### Cameras, lighting, samples and metric definitions

Same cameras and read-only inputs as `docs/pt-reference-views.md`, all **1920×1080**, Metal hidden-window,
no UI, IBL enabled, no diagnostic shader overrides. The source camera vertical FOV is **45°**; that is source
provenance, not a new GPU projection-CBV readback. Poses and automation-frame numbers below are independently
checked against each launch's actual `marker=settled` and `[FRAME_DUMP] marker=written` logs.

| capture(s) | scene / position; yaw, pitch | warmup/motion/hold | actual written frame | reference |
|---|---|---|---:|---|
| `sponza_s8` | Sponza / **(8,6.2,−5.2); 168°,−5°** | 8/2/300 | **309** | cloister **8192 spp / 8 vertices** |
| `sponza_s2`, `sponza_s3` | same | 6/2/200 | **207** | same canonical reference, original Step-2 drift guard |
| `room_s4`, `room_s8`, `room_s8ns` | `tests/assets/emitter_room/emitter_room.gltf` / same pose | 6/2/200 | **207** | room **1024 spp / 8 vertices**; Step 4 additionally compared to historical **1024 spp / 4 vertices** |
| `lit_s8` | Sponza / same pose; **128 static analytic test lights** | 8/2/120 | **129** | multilight **512 spp / 8 vertices** |
| `view_dark` | Sponza / **(8,1.7,−12); 0°,0°** | 8/2/300 | **309** | dark-corridor **1024 spp / 8 vertices** |
| `view_balcony` | Sponza / **(0,10,0); 90°,−40°** | 8/2/300 | **309** | balcony **1024 spp / 8 vertices** |

All except `lit_s8` use `--no-test-lights`; `room_s8ns` adds `--no-sharc`. Current RT source/default profile:
**8 vertices**, trace/denoise scale **1.0**, preset **4 diffuse + 4 reflection rays/px/frame where enabled**,
indirect spatial iterations **3/2**. Step 2 has no reflection dispatch. These ray/vertex counts are checked
source settings, not new GPU CBV measurements or fixed accumulated RT spp. RT automation does not move the
camera, regardless of the nonzero `motion-frames` argument. Reference spp are the canonical input provenance,
not fresh convergence measurements; **no PT reference was regenerated**.

All six reference hashes match the camera document and T002: cloister **`0117d273a601…`**, room8
**`22f8895169fb…`**, room4 **`af1fd577ebf9…`**, multilight **`d4dc183c444f…`**, corridor
**`8bdb4ea2eb6a…`**, balcony **`a34d71c3de73…`**. Full SHA-256/path/spp/depth values are in
`harness/references.json`, root `reference-hashes.sha256` and the analysis JSON. Obsolete reference sidecars
remain untouched and are not treated as current identities.

Metrics keep the domains separate:

- **Display p50 / near-black / chroma** use existing `rt_step_parity.stats`, checked against a separate
  calculation with the same `engine_display` ACES fit + gamma **2.2**, exposure multiplier **1**, no fitted or
  adaptive exposure. Near-black is display luma **<0.02**. The old `rt_compare_reference.py` CLI's **20%**
  median guard is **not used**; the existing harness **15%** guard is retained.
- **Linear mean/P99.9/ROI** use raw HDR PFM luminance **(0.2126,0.7152,0.0722)**. Realtime default Q32 remains
  in the image; Reference's late copy bypasses it. These are not pre-Q additive estimator samples.
- ROI bounds are **top-left origin, native pixels, xyxy half-open after PFM load's bottom-up row flip**.
  Required cloister ROIs: vault **[700,20,1500,300)**, mirror **[1000,230,1500,420)**, floor
  **[700,800,1500,1075)**, each **±15% linear mean**. Extra-view horizontal thirds span full width at
  y **[0,360), [360,720), [720,1080)**; their means and each full-frame mean retain **±12%**.
- Additional horizontal thirds and vertical thirds (x **[0,640), [640,1280), [1280,1920)**) are computed
  for every image/reference pair. For the room these are **diagnostics with no pre-existing regional
  numerical gate**, not a new threshold or a substitute for the original room display gates.

### Fresh whole-frame and regional measurements

Only metrics in the stated existing gates determine acceptance; the remaining values are explicit diagnostics.

| default Step 8 view | linear mean error | display p50 | near-black delta | display chroma |
|---|---:|---:|---:|---:|
| cloister | **+1.98966%** (diagnostic) | **+1.39437%** | **+0.49224 pp** | **−0.67470%** |
| dark corridor (historic camera name) | **−0.28915%** | +0.38028% | +0.00000 pp | +0.08171% |
| balcony | **−5.59425%** | −2.68354% | −0.01157 pp | −1.37810% |
| emitter room | **+0.88600%** (diagnostic) | **+0.83079%** | **+0.00000 pp** | **+1.07199%** |

Cloister/room display columns are the original required ±15%/+2pp/±15% guards. Extra-view display columns
are informational; their authoritative gates are linear full/band means, not a replacement display threshold.

| required linear region | error | unchanged gate |
|---|---:|---|
| cloister vault / mirror / floor | **+3.61017 / +3.36869 / −0.78413%** | ±15% each: PASS |
| balcony top / middle / bottom | **−6.92893 / −6.86551 / −2.93410%** | ±12% each: PASS |
| corridor top / middle / bottom | **−0.09250 / −0.36566 / −0.41965%** | ±12% each: PASS |

| room comparison | display p50 / near-black / chroma | linear mean (diagnostic) | decision |
|---|---|---:|---|
| Step 4 RT8 vs PT8 | **−1.64914% / +0 pp / +1.48476%** | **−1.65058%** | original row PASS |
| Step 4 RT8 vs historical PT4 | **+7.93594% / +0 pp / +9.86229%** | **+12.71839%** | original row PASS; **not matched depth** |
| Step 8 RT8 vs PT8 | **+0.83079% / +0 pp / +1.07199%** | **+0.88600%** | original row PASS |
| Step 8 no-SHaRC RT8 vs PT8 | **−0.52466% / +0 pp / −0.84777%** | **−0.20231%** | original diagnostic configuration PASS |

Room regional numbers are also retained rather than inferred from the whole image. Step 8's linear
horizontal thirds are **+0.93988 / +0.85922 / +0.85640%**, vertical thirds
**+1.64684 / +0.50213 / +0.62878%**. Across the six diagnostic regions, canonical Step 4 ranges
**−3.76187…−0.06506%**, Step 8 **+0.50213…+1.64684%**, no-SHaRC **−0.53082…+0.22285%**. The
mismatched-depth historical PT4 comparison includes a left-third **+16.13265%**; it is explicitly reported,
not described as passing an invented ±15% regional rule. Its required original display gate passes, and
the current matched-vertex-count PT8 comparison is reported separately. No inference of matched estimators
or a stage cause follows from matching vertex counts.

| shared/final guard | measured |
|---|---|
| independent recomputation vs native harness serialization | **12/12 rows, 32/32 scalar criteria PASS**, all native serialized gate quantities agree |
| Step-2 relative guard / near-black | **+14.718 pp / +10.410 pp**, original +10…+19 / ≤13: PASS |
| 128 lights linear mean/P99.9, mirror excluded | **−2.189 / −13.373%**, original ±15/±30: PASS; inclusive **−2.551/−13.233%** also reported |
| room cache-on/off p50 diagnostic | **+1.363%**, original −1…+4: PASS; no new causal interpretation |
| effect and startup | **`VERDICT: PASS`, exit 0**, no URI escape / decoded-first-frame guard PASS |
| standalone furnace | **4 PASS**: miss meanE **3.13580**, hit **3.14062**, refwhite **3.14159**, tint G/R=B/R **0.25000**; hitgray/normal remain **2 diagnostics** |
| boundary / framework / signal source guard | **3/3 / 126 checks, 0 failures / 5/5** |
| CPU-only tooling contract | **13 tests, 0 failures, 0 errors** |
| Ninja Release / Ninja Debug / Xcode Debug builds | **exit 0 / 0 / 0** |
| new images vs frozen T002 / previous T004 | **9/9 / 9/9 byte-identical**; repeatability, not interactive variance or estimator convergence |
| preservation | **646/646** protected files, **53/53** asset dependencies, **17/17** reference-directory inputs and T002 **115/115** artifacts unchanged |

The contact sheet was inspected: it contains all four expected views, not missing/black substituted images.
It shows residual differences (especially edges/reflective structure in the ×8 display-difference panels),
not pixel parity. This is a downsampled diagnostic derived from the same PFMs, **not a new FinalColor readback
or a quantitative no-artifact criterion**. Gate math uses full-resolution floats only.

### Documentation corrections, retractions and remaining scope

**Retract the stale descriptive reference-statistics table** in `docs/pt-reference-views.md` for the unchanged
current hashes: dark mean **0.29405 → 0.29324165**, P99.9 **1.0021 → 0.99946463**; balcony mean
**0.34926 → 0.34946480**, P99.9 **7.8519 → 7.84099436**, with band values recomputed as well. The main hash/
budget table already identified the current files; this correction does **not** regenerate/rebaseline a
reference or explain any renderer-stage gap. The raw PFM bytes, input identities and all gates are unchanged.
The regeneration recipe now explicitly includes the current shared **`--ibl`** gate and points to a fresh
`/tmp` destination rather than suggesting canonical-input overwrites. **No regeneration command was run.**
The room4b label is clarified as historical, not a current matched-budget acceptance.

**Acquisition annotation corrections:** a preliminary T005 document draft carried forward the old
`3992eb2f…` executable hash; it is withdrawn for this run, whose preflight/capture/final hash is consistently
**`3d3d23d2408e…`**. Likewise the initial evidence-wrapper furnace caption guessed “split Step 3”; the actual
standalone furnace startup reports logical **Step 0**, while its legacy env-driven furnace path forces the
trace/readback (hit readback recorded at **frame 20**). The caption is corrected and original logs retained.
This existing furnace proves its analytic identity only, **not** a new nominal Step-0/3/8 dispatch audit.
Neither annotation correction changes an image, numerical result, gate or production code.

T001's retraction of the old **−27.4% corridor / −10.6% balcony** readings remains in force; this fresh run
again measures **−0.28915% / −5.59425%**. No new ablation was performed, so no GI/cache/denoiser/reflection
root cause is inferred from any full/region error. T003's E/Lo and Q32 distinctions and T004's failure-contract
corrections remain unchanged. No SC-02 recovery was measured; **≤73 frames** remains the target.

Failure frames: **none** for any required T005 gate or build. All nine actual written frames are archived in
`harness/frames/` at the logged **309/207/129** boundaries above; `harness/failures/` is empty. The analyzer's
historical self-check and this run both succeeded without a source experiment, retry or criterion change.
All experiments are finished; no unfinished renderer/shader experiment exists to revert.

This completes **SC-01 static multi-view/room regression** and its **FR-04 metric/domain/camera/budget
provenance**, not all SC-01 or FR-01…FR-05. **T006 remains open** for real editor two-switch sequences,
camera switch, resize and histories; T007 for reference restart/target samples. Dynamic/mesh-emitter response,
SC-03 equal-estimator reflection analysis, performance and new reference convergence are not measured here.
Metal is the only runtime column verified; Vulkan remains unrun (carried KosmicKrisp API 1.3/no-ray-query
blocker), D3D12 remains unrun without Windows.

Only `tasks.md`, this evidence log and `docs/pt-reference-views.md` changed. Existing tracked user diff/index,
non-task sources, resource status and all read-only inputs remain intact, with pre-edit document copies and
hash checks archived. No public/native RHI contract, backend lowering, sync, resource lifetime, shader ABI/
reflection, workaround or renderer default changed; no backend README update is needed. No commit, staging
or generated source artifact was added. Evidence-only analysis scripts, PFMs, PNGs, logs and helper binaries
stay under `/tmp/hybridrt003/`; required build outputs remain in the existing ignored build trees.

## T006 — Actual editor Step-8 switches, camera cut, resize and bounded history observability (2026-12-09 UTC)

**Measured first:** actual **visible, UI-on, non-automation Metal editor**, **390 HDR + 390 final-output PNG**
frames, normal app exit **0**. Mode requests **40/100/160** apply **Step 0→8→0→8**, with two real Step-8 entries.
Final-display onset lag **2/2/2 frames**, recovery **10/1/2 frames**, contour displacement **0/0/0 px**.
Camera cut recovery **19 frames**; real OS-window/viewport resize recovery **17 frames**. All meet the
**predeclared ≤20-frame** bound. The actual display settling band is **1.201091%**, HDR **2.873597%**, each
computed from its own pre-switch quiet segment with the unchanged **1% floor**; these are **not fixed-1%
results**. Final ordinary effect regression is **`VERDICT: PASS`**, all 12 rows, and all required builds/guards
are green; default PFMs remain **9/9 identical to T002**.

**Decision: complete T006 only as the bounded observable switch/camera/resize test.** CPU reset/request and
resource-invalidation frames are recorded below; **GPU per-pixel alpha/tap validity is not measured** and
universal FR-02 is not declared complete. T007's ReferencePT restart/mutation work remains unchecked. No
production lighting, shader, RHI, history-reset algorithm, reference, exposure or spec threshold was changed.

**Important persistent level difference:** final-display settled means change by **+355.288% / −76.917% /
+308.192%**, raw HDR **+51.502% / −33.056% / +47.578%**. The predeclared test checks transients/geometry,
not DDGI/RTGI absolute-brightness parity. These large offsets are **not** called physically correct or
“expected” in magnitude, are not normalized away, and receive **no stage attribution** without an ablation.
This completion is not product approval of cross-mode brightness equivalence.

### Evidence identity and changes

Evidence ID/root: **`T006_20261210_024847`**, **`/tmp/hybridrt003/T006_20261210_024847/`**. Local directory
stamp; logs record UTC. Root `run.txt`, `captures.txt`, `metrics.json`, `summary.txt` and `verify-final.py`
index/recompute the assertions. Host: **Apple M3 Ultra, 60 GPU cores, Metal 4, arm64, macOS 27.3 (26C5056a),
Xcode 27.2 (27B52), SDK 27.2**. Release SHA-256 for the executed final diagnostic build is
**`b41af9cfab58bc8286ae01e1d6e53735636c1a32514f0a02f8b33ab7b6d5029d`**; Ninja Debug
**`ff33795cb09f75bb0e4db4c624306083db56ca905e09d06bc220de8a1d5b7d31`**. This remains dirty HEAD `b86b92e`,
not clean-HEAD reproducibility. No new API/shader-validation matrix or performance evidence is claimed.

| artifact | evidence |
|---|---|
| `baseline/` | fresh pre-change complete effect/build/furnace/boundary/framework/source gates, all PASS |
| `before-switch/` | original boolean-only hidden/no-UI editor, 240 raw frames; original and corrected tool reports, explicit controller termination |
| `before-contour-counterexample.json` | CPU-only true 24-pixel translation reported as zero by original helper |
| `originals/`, `*.agent-diff.txt` | pre-task source/doc snapshots and task-local diffs, preserving unrelated user work |
| `editor/` | actual visible editor, full invocation/log, 390 PFM + 390 direct final-output PNG, app exit 0 |
| `editor-analysis/` | separate HDR/display tool reports, absolute frame IDs, state/history map, image hashes, camera/resize curves and contact sheet |
| `post-decision-analysis/`, `final-domain-recheck/` | subsequent CPU recomputations of those same actual images, identical metrics/hashes, including final Euclidean ≤1px guard; not another GPU run |
| `negative-cli-missing_onset/`, `negative-cli-nonfinite/` | CPU-only controlled rejection: actual CLI exits **1 / 2** |
| `final-analysis-unit-tests/`, final `final-analysis-unit-tests-norm/` | **10/10 CPU-only** switch-analysis contracts, including PNG input and Euclidean displacement boundary; no backend claims |
| `final-gates/` | post-change normal complete gate sweep, including both required build trees |
| `decision-*`, `decision2-*` | compact measured packet/options/falsifiers, unavailable-decider attempts with verbatim outputs and agent decision |
| `workspace-preservation.json` | protected-source/index/resource/input checks and T006-only checkbox transition |

Changes are narrowly scoped:

- `app/MinimalLatestApp.h`: the existing env-gated test now applies the same **preset + deferred config +
  deferred Intro schedule** as UI mode selection, rather than flipping only `rtgiEnabled`. Camera-cut and
  real **SDL3/OS** window-resize inputs exercise the ordinary camera/ImGui viewport path. Optional final-output
  PNGs and explicit end-of-sequence close make the run bounded. The **record-worker wait exists only in the
  explicitly enabled capture branch**; no ordinary-editor hidden wait was added.
- `render/rt/SignalReconstruction.cpp`, `render/GPUDrivenRenderer.cpp`: read-only env-gated logs of actual
  encoded reset push/kind/extent/slots and resize invalidation. No resource/barrier/history math changes.
- `tools/rtgi_switch_stability.py`: absolute frame IDs, contiguous/finite/fixed-shape validation, bounded
  event windows, explicit verdict/nonzero exits, preservation of out-of-range displacement and distinct
  `pfm`/`png` domains. `tools/test_rtgi_switch_stability.py` adds 10 CPU-only contracts.
- Quickstart documents test-only env inputs, output lag/domain, real resize, actual band calculation and
  history limitations. No backend workaround, README, shader reflection or public RHI update is needed.

### Commands, cameras and sample budgets

From the worktree root; choose **new** output directories on reproduction, not these archived paths:

```sh
E=/tmp/hybridrt003/T006_20261210_024847
bash "$E/baseline/run-gates.sh"
bash "$E/run-before-switch.sh"
# After the minimal test/observability changes:
(cd build-macos-xcode26 && ninja -f build-Release.ninja Demo:Release)
bash "$E/run-editor.sh"
python3 "$E/analyze-editor.py"
python3 tools/test_rtgi_switch_stability.py --tool tools/rtgi_switch_stability.py --out "$E/final-analysis-unit-tests"
bash "$E/final-gates/run-gates.sh"
python3 "$E/revalidate-after-decision.py"
python3 tools/test_rtgi_switch_stability.py --tool tools/rtgi_switch_stability.py --out "$E/final-analysis-unit-tests-norm"
python3 "$E/final-domain-recheck.py"
python3 "$E/verify-final.py"
git diff --check
```

The real editor command in `run-editor.sh` is:

```sh
MGIP_RTGI_TOGGLE_FRAMES=40,100,160 \
MGIP_RTGI_CAMERA_CUT=220,8,6.2,-5.2,168,-5 \
MGIP_RTGI_WINDOW_RESIZE=300,1280,720 \
MGIP_SEQ_DUMP_DIR="$E/editor/frames" MGIP_SEQ_DUMP_FROM=10 MGIP_SEQ_DUMP_TO=399 \
MGIP_SEQ_DUMP_LDR=1 MGIP_SEQ_EXIT_AFTER_DUMP=1 MGIP_RTGI_HISTORY_TRACE=1 \
  timeout 600 build-macos-xcode26/Release/Demo --backend=metal
```

**No `--automation`, `--viewer`, `--no-ui`, synthetic test lights, scene override or initial camera override.**
This is a real visible editor using its default Sponza document and normal docked viewport, not physical
mouse/keyboard gesture replay. Startup free-camera position is **(8,1.5,0), yaw 180°, pitch 0°**; pose cut at
host frame **220** requests **(8,6.2,−5.2), yaw 168°, pitch −5°**, confirmed by subsequent state logs and
output. Initial logical window is 1920×1080; actual docked color extent is **1103×1061**. The frame-300 real
window resize requests **1280×720 logical pixels**; actual color extent becomes **463×701**, not 1280×720.
The first matching resized output is **301**. This is not a framebuffer-size simulation. Source FOV is 45°;
no new projection-CBV readback is claimed.

RT uses the UI Step-8 preset **4 diffuse + 4 reflection rays/px/frame**, default **8 vertices**, scale **1.0**;
no fixed accumulated RT spp is asserted. Ordinary editor exposure/post/TAA/IBL/light defaults remain unchanged,
not overridden to match the automation profile. The IBL-enabled camera-reference catalog is hash-recorded
for input preservation only: **it is not a same-pose/lighting reference for this editor sequence**. Settling
uses stable segments of this actual run, not a newly rendered PT reference. No canonical reference was
regenerated and no PT convergence is measured.

Dumps occur at frame start before test events: HDR and PNG read the **previous completed scene/output**.
A deferred GI request at 40 applies at host **41**, first affected output **42**. Camera cut at 220 first
changes output **221**; resize at 300 first changes extent in **301**. `SeqState` is the **current frame-start
configuration**, not blindly the submit state of the same-numbered readback. Render-history lines carry both
render frame and `RTGI_EDITOR_FRAME=<host>` to keep the correspondence explicit.

The two domain analyses call the actual tool on a fixed-camera/extent **10…219** subset (symlinks to owned
frames), using `--toggles 40,100,160 --format pfm|png --json <report>`. Camera **221…299** and resize
**301…399** are measured separately against stable **280…299 / 380…399** means; no phase correlation across
different sizes is used. PNGs are direct final-output readbacks, not CPU-tone-mapped PFM images; luma uses
RGB code values /255. HDR uses linear-luma weights 0.2126/0.7152/0.0722. Neither domain is a per-pixel
flicker/ghost metric or desktop-compositor screenshot.

### Predeclared acceptance and actual measurements

`acceptance.txt` was written before the fresh editor capture: lag **≤3**, **three consecutive quiet changes**,
recovery **≤20**, settled fluctuation ≤the measured pre-switch band, fixed-camera contour **≤1 px**,
continuous finite/nonblack frames and actual preset/camera/size evidence. The level difference itself is
reported rather than constrained to a false equal-estimator target. Band is
**max(3×median quiet pre-switch variation, 1%)**. The old implementation's “quietest window” prose was wrong:
it used the first startup samples. The corrected code deterministically uses the quiet window immediately
preceding the first event; the policy and actual bandwidth are explicit, not widened after the outcome.
No numerical criterion in `spec.md` was changed, including **SC-02 ≤73 frames** (not measured here).

| final display PNG | onset / lag | recovery | post-settle fluctuation | contour dy,dx | result |
|---|---|---:|---:|---|---|
| request 40, DDGI→Step8 | **42 / 2** | **10** | **1.082444%** | **0,0 px** | PASS at measured **1.201091%** band |
| request 100, Step8→DDGI | **102 / 2** | **1** | **1.035044%** | **0,0 px** | PASS |
| request 160, DDGI→Step8 | **162 / 2** | **2** | **0.991894%** | **0,0 px** | PASS |
| camera cut 220→output221 | first mean error **9.24985%** vs final segment | **19** | **0.073497%** | not a zero-motion test | PASS ≤20 |
| resize 300→new output301 | first mean error **9.80253%** vs final segment | **17** | **0.066470%** | cross-size correlation not used | PASS ≤20 |

| raw HDR | recovery | post-settle fluctuation | contour dy,dx |
|---|---|---|---|
| three GI requests | **2 / 1 / 1** | **1.876449 / 1.503267 / 2.059996%** | **0,0 / 0,0 / 0,−1 px** |
| camera / resize | **4 / 3** | **0.252915 / 0.815127%** | not fixed-camera comparisons |

The HDR band is **2.873597%**, different from the display **1.201091%**. These measured, domain-specific
bands are not called “1.00% stability” and must not be compared directly to the historical fixed/startup-band
readings. All **390/390** images in each format are finite and have nonzero rendered luminance. The contact
sheet `editor-analysis/final-output-contact-sheet.png` was inspected: it retains the large mode-level change,
the initially noisy post-cut/post-resize frames and the final settled viewport. No picture is substituted or
cropped out of the metric domain.

### History frames: observed flags versus unmeasured pixel state

- First Step-8 submission, **host41 / render42**: actual encoded indirect kinds **0/1** have **reset_push=1**.
  The final output changes at sample42. Later same-pose/same-light re-enable preserves the existing history
  (`reset_push=0`); it is not falsely logged as a global clear.
- Camera cut at **host220**: encoded `reset_push` remains **0**. The existing shader has depth/normal/UV
  reprojection rejection; this run **does not GPU-count rejected taps or read history alpha**. The measured
  19-frame display stabilization is evidence of this tested output, not proof of universal surface-history
  correctness or a new camera-clear policy.
- Resize at **host300 / temporal300**, old/new **1103×1061→463×701**: actual resize log records
  **taa_valid=0, surface_valid=0**. Existing resize code recreates/clears size-dependent histories. The next
  output has the new extent; source and CPU resource-invalidation/encoded-request evidence are reported,
  not renamed GPU-alpha proof. Startup also records an extent reset 1920×1080→1103×1061 at temporal1.

No production global reset, implicit fallback, signal weight, reuse policy or shader binding was changed to
force these numbers. GPU per-pixel history validity and other scene/lighting/camera cases remain explicitly
unverified; this task closes observable events/reset-frame/stable-segment checks, not all FR-02.

### Retractions, failed attempts, guards and decision record

**Retract the old unqualified Step-8/UI-equivalence reading of the boolean-toggle test.** The pre-patch run
really flips `rtgiEnabled` at 40/100/160, but Intro remains logical **Step0**, legacy hybrid `features=4`,
not the default Step-8 preset/schedule. Its old-tool numeric curves remain valid for that legacy path:
lag **2/2/2**, recovery **1/1/1**, post fluctuations **0.78/0.49/0.73%** at the old **1.00%** band. Reanalysis
with the corrected tool still measures zero contour displacement and passes at its independently derived
**1.19%** band. Neither run is relabelled a full Step-8 test. The new actual Step-8/visible-PNG sequence above
supersedes that claim for T006.

**Retract the general zero-displacement guarantee of the old helper.** A controlled **CPU-only 24-pixel**
translation returned **(0,0)** because out-of-search peaks were clamped to zero. The corrected helper returns
**(0,−24)** and fails excessive displacement instead. This falsifies the guarantee, not automatically every
historical zero reading; the same actual legacy frames were rechecked and really return zero here. The old
CLI also returned 0 without checking stability and could skip missing windows; the corrected CLI returns
**1** for a measured missing-onset case, **2** for non-finite input. **10/10** CPU-only tests cover displacement,
absolute IDs, missing/duplicate frames, insufficient windows, missing onset, PNG inputs and invalid shapes/
values. Synthetic arrays are not backend runtime evidence.

The original plain editor did not self-terminate with `--auto-exit --hold-frames=240` absent automation.
After **240/240** requested frames were written, the controller sent SIGTERM **only to its own Demo**, keeping
actual exit **143** in the legacy evidence. The new explicit capture-only close ends normally at exit **0**.
No unrelated process/session was terminated. The first instrumentation build failed (**Ninja Release exit1**)
because a facade implementation getter was private and the apparent GLFW layer was actually SDL3.
`build-instrumentation.log` preserves that failure. The correction uses existing public facade state and
`SDL_SetWindowSize`, not a new native getter; `build-instrumentation-retry.log` and all final builds are exit0.
No incomplete experiment remains in the tree.

The compact decision question/options/predeclared acceptance/falsifiers are preserved in
`decision-packet.txt` and `decision-packet-complete.txt`; the latter prominently includes the large persistent
mode-level offsets. Asked with the prescribed interface, twice:

```sh
timeout 100 pi --model gemini/gemini-4-neon -p "$(< "$E/decision-packet.txt")"
timeout 60 pi --model gemini/gemini-4-neon -p "$(< "$E/decision-packet-complete.txt")"
```

Both requests were **unavailable within the bound, exit124**, **zero-byte answers** preserved verbatim in
`decision-answer-verbatim.txt` / `decision2-answer-verbatim.txt`. Stderr verbatim is **`Request was aborted`** /
**`Request aborted`** respectively. No provider/model/auth cause or decider recommendation is invented.
Options were **A** bounded observed T006 completion with explicit GPU-alpha/level-parity limitations,
**B** add GPU tap/alpha readback before completion (shader/ABI scope/cost), **C** retain T006 open pending that
extra evidence. Agent chose **A**, not product approval of absolute brightness: no predeclared condition was
waived, no estimator/default/exposure was tuned, and image-quality-first favors faithful Step8/full-res output
and reporting the level difference instead of hiding it. `decision-record.txt` preserves the reasoning and
reopening falsifiers. Subsequent validation: `post-decision-analysis/` reproduces the same actual-image metrics;
final verification after the second request rehashes **all 780** input images and checks the final green gates.
This is CPU revalidation plus a post-change gate sweep, not a fabricated second editor GPU capture.

| final guard | result |
|---|---|
| pre-change and post-change full effect sweeps | **12/12 image rows, `VERDICT: PASS`, exit0**, startup guard PASS |
| standalone furnace in both sweeps | **4 PASS + 2 expected diagnostics** |
| RHI boundary / framework / source guards | **3/3 / 126 checks, 0 failures / 5/5** |
| existing T004 CPU tool contracts | **13/13** |
| new switch-analysis CPU contracts | **10/10** |
| Ninja Release / Ninja Debug / Xcode Debug | **exit0 / 0 / 0** in both complete sweeps |
| final normal renderer output vs frozen T002 | **9/9 PFM hashes identical** |
| protected work and inputs | **641** non-target original files, **53 assets / 17 reference-directory files / 115 frozen T002 artifacts**, index/resource status preserved |

Failure frames: no required final gate or declared editor stability check fails. Actual transition frames
**42,102,162,221,301…** remain in `editor/frames/`; early post-cut/resize noise is retained. The original false-zero
CPU counterexample, negative-CLI fixtures, controlled legacy termination and compile-failure logs are retained
separately and are never counted as Metal successes. Only the three diagnostic app/renderer sources, switch
analysis/test and task/quickstart/evidence docs changed. Existing unrelated user changes remain intact.
No native API escape, ordinary-submit synchronization, early release, resource reuse, shader ABI/reflection,
workaround or backend contract change was introduced; all generated images/binaries/logs remain outside source
under `/tmp/hybridrt003/` or the existing ignored build trees. No staging or commit was performed.

T006 does **not** validate physical mouse/keyboard gesture routing, ReferencePT mutation/restart (T007), GPU
per-pixel history/alpha, estimator parity, SC-02 recovery, mesh-emitter behavior, performance or a new API
validation matrix. Metal alone was run; Vulkan remains unrun (KosmicKrisp1.3/no-ray-query), D3D12 unrun
without Windows. **SC-02 ≤73 remains unchanged and unmeasured.**

## T007 — Reference restart on actual material/camera/light/geometry changes (2026-12-09 UTC)

**Measurements first:** **4/4 mutation classes** now restart actual Metal ReferencePT from
**128→32→64→96→128 spp**, then stop dispatching while the fixed input remains unchanged. Final 128-spp
images match independent fresh-state controls **6/6 byte-for-byte**; the **first 32-spp block after restart**
matching fresh 32-spp controls is **5/5**, proving the old accumulation was overwritten rather than merely
resetting a CPU counter. **166 CPU state checks / 0 failures**. Final normal effect **12/12 PASS**, furnace
**4 PASS + 2 diagnostics**, boundary **3/3**, all required builds exit **0**, default images **9/9 identical
to T002**. **Decision: complete T007 only.** No product/default choice or decider consultation was required
for this unambiguous FR-02 invalidation correction. T008 onward remain unchecked.

**Observed defect before fixing:** same-count analytic-light **A→B** changes the uploaded key
**13740961482029997649→5869676326797462250**, but the old Reference revision stays
**486942757701129119**, count stays **128**, dispatch stays **0**. B's stable image is still byte-identical
to A, not a fresh B reference. Versus that B control, **6,212,265 / 6,220,800 RGB channels differ**, maximum
absolute RGB **0.67785645**, linear mean luma **0.24289148 vs 0.13403007** (**+81.22163%**). This is an
isolated stale-reference result, not an RTGI estimator/denoiser or light-energy attribution.

### Evidence identity and impact boundary

Evidence ID/root: **`T007_20261210_032922`**, **`/tmp/hybridrt003/T007_20261210_032922/`**. Local directory
stamp, UTC in run logs. Root `run.txt`, `captures.txt`, `metrics.json`, `summary.txt`, `analyze-reference.py`
and `verify-final.py` index/recompute the task. Host checked: **Apple M3 Ultra, 60 GPU cores, Metal 4,
arm64, macOS 27.3 (26C5056a), Xcode 27.2 (27B52), SDK 27.2**. HEAD remains `b86b92e` with the preserved
dirty implementation, not a clean-HEAD renderer. Initial diagnostic/reference override environment was empty.

| packet | contents / status |
|---|---|
| `acceptance.txt` | predeclared sample-block/reset/independent-control and green-guard acceptance |
| `baseline/` | fresh pre-change complete standard Metal effect/build/furnace/boundary/framework guards, PASS |
| `before/` | actual pre-key-fix material/geometry/camera/light runs and fresh controls; old light failure and first invalid camera control preserved |
| `before-light-image-error.json`, `before-observations.json` | measured same-count stale-image gap and original event/key/count observations |
| `after/` | rebuilt, recaptured four mutation classes and six fresh 128-spp controls; real app exits all 0 |
| `single-block/` | five additional fresh **32-spp** controls, all exits 0, for the actual first post-restart outputs |
| `reference-analysis/metrics.json` | four class audits, exact epochs/counters/inputs, six final-control comparisons and failure provenance |
| `reference-analysis/one-block-controls.json` | five **exact first-block** image comparisons, with SHA-256s |
| `reference-analysis/raw-image-hashes.json` | all **397** actual PFM hashes (before, after and single-block), retained and rechecked |
| `reference-analysis-initial-rejected/`, initial analyzer/log | failed CPU acquisition assumption retained, not counted as a renderer test failure or silently overwritten |
| `reference-state-test.cpp`, binary/build/log | actual `ReferencePathTracer.cpp` CPU state path, **166/0**, not backend evidence |
| `final-gates/` | full post-fix standard image/build/standalone guard sweep, PASS |
| `originals/`, task-local source diffs, preservation/manifest files | original user state, exact patch identity, input/source preservation |

Executable identities are **per run**, not inferred from equal images:

- Pre-key-fix diagnostics / `before/`: **`896ddd62ab45c7433e05e1fc02488813a6eef865b1cbe67955003c9671ce77bd`**.
- Post-key-fix mutation + 128-spp controls / `after/`:
  **`0eb41ac24a8db58c634fd84b1c87bc9fdb7517080f9ed5e338f605b0bb7fe455`**.
- Final rebuilt Release / final standard guards + 32-spp controls:
  **`0e1274559de848deed38d401cebc8347d9c0b340b752bf77e93d96aa0d0132e4`**.
- Final Ninja Debug furnace binary: **`969ae2451a51b469db839526718143d7371177072f03630b4c0d75fd2c58c20c`**.

All case `captures.txt` / `metrics.json` retain the actual launch binary hash. Final build-tree rebuilds do
not imply executable identity with the earlier case binary; no unmeasured cause for those binary differences
is asserted. The image equalities are direct byte comparisons, not a source/build-identity claim.

### Minimal correction and observability

`introAdvanceReference` itself already resets sample count on an input revision and stops at the target.
The missing dependency was in `GPUDrivenRenderer::recordIntroReference`: counts and source `SceneLight`
properties did not represent same-count movement in the **actual uploaded world-space light list**. The
functional patch adds that existing **64-bit `getLightContentKey()`** to the reference revision, without
conversion to float. It reuses the already-computed light-resource key: **no new lock, allocation, queue
wait or GPU resource**. Scene publication, shader sampling, 32-sample merge, ray/vertex defaults, exposure,
clamps, reference target and production history algorithms are unchanged.

Read-only `MGIP_REF_REVISION_TRACE` observability now emits `RefAccum` **after successful command encoding /
composition**: render/host/time, revision/key/generation, before/after/target, actual dispatch flag,
first_sample/overwrite root constants, extent and **bound camera/forward/projection**. This alone is still
CPU command evidence; the new raw image controls independently verify GPU output.

`app/MinimalLatestApp.h` adds `MGIP_REF_MUTATION=material|geometry,frame`, restricted to the existing
**emitter_room.gltf** editor document. It dispatches the normal inspector command and publication path,
never saves a file, manually forces a reference revision, or manually resets the accumulator. The controls
modify **copies** of the room JSON in this task's `/tmp/inputs/` only. Original room, `resources/`, Sponza,
white-mirror material, canonical PFMs and sidecars remain read-only. Signals/quickstart document the tested
epoch and acquisition contract; public RHI, backend lowering, shader ABI/reflection and pipeline map are unchanged.

### Exact commands and acquisition conditions

From the worktree root; archived scripts contain every complete argument/environment list. Existing output
names are immutable evidence: choose new stage/output names on reproduction.

```sh
E=/tmp/hybridrt003/T007_20261210_032922
bash "$E/baseline/run-gates.sh"
# Add only event/trace observability, before fixing the revision dependency:
(cd build-macos-xcode26 && ninja -f build-Release.ninja Demo:Release)
python3 "$E/run-reference-cases.py" before
# Minimal actual-light-content key correction, rebuild and recapture every class/control:
c++ -std=c++20 -I. "$E/reference-state-test.cpp" render/rt/intro/ReferencePathTracer.cpp \
  -o "$E/reference-state-test"
"$E/reference-state-test"
(cd build-macos-xcode26 && ninja -f build-Release.ninja Demo:Release)
python3 "$E/run-reference-cases.py" after
bash "$E/run-final-gates.sh"
# This waits for the standard final guard sweep before the extra reference controls:
bash "$E/run-single-block-controls.sh"
# Its exact real-render command:
python3 "$E/run-reference-cases.py" single-block --target-spp 32 \
  --only control-material control-geometry control-camera control-light-B control-light-off
python3 "$E/analyze-reference.py"
python3 "$E/verify-final.py"
git diff --check
```

The before and after stages each contain **10** actual app invocations; the extra single-block stage has
**5**. Every invocation uses **Metal**, hidden window, no UI, `--pt-reference --pt-ref-samples=128` (or 32
for the final controls), **`--ibl`**, actual **1920×1080** reference/output extent. Ordinary Reference uses
**8 vertices**, no firefly clamp, **32 spp/dispatch**. All requested 128-spp epochs complete in **four**
dispatches; target completion is **not a new statistical/noise convergence result** or a replacement
canonical reference.

Representative commands emitted by the runner:

```sh
# In-memory material/geometry; <kind> is material or geometry, each in a new directory.
MGIP_REF_MUTATION=<kind>,40 MGIP_RTGI_CAMERA_CUT=0,8,6.2,-5.2,168,-5 \
MGIP_REF_REVISION_TRACE=1 MGIP_RTGI_HISTORY_TRACE=1 \
MGIP_SEQ_DUMP_DIR=<run>/frames MGIP_SEQ_DUMP_FROM=30 MGIP_SEQ_DUMP_TO=69 \
MGIP_SEQ_EXIT_AFTER_DUMP=1 \
  build-macos-xcode26/Release/Demo --backend=metal --hidden-window --no-ui \
  --pt-reference --pt-ref-samples=128 --ibl --no-test-lights \
  --scene=tests/assets/emitter_room/emitter_room.gltf
# Actual A->B->off Reference-only event; not T008 realtime-recovery acceptance:
MGIP_LIGHT_SCRIPT=0.5,1.0 MGIP_REF_REVISION_TRACE=1 MGIP_RTGI_HISTORY_TRACE=1 \
MGIP_SEQ_DUMP_DIR=<run>/frames MGIP_SEQ_DUMP_FROM=20 MGIP_SEQ_DUMP_TO=89 \
MGIP_SEQ_EXIT_AFTER_DUMP=1 \
  build-macos-xcode26/Release/Demo --backend=metal --hidden-window --no-ui \
  --pt-reference --pt-ref-samples=128 --ibl --scene=tests/assets/emitter_room/emitter_room.gltf \
  --automation=rt-sponza-cloister --warmup-frames=4 --motion-frames=2 --hold-frames=100 --with-test-lights
```

Material/geometry/camera tests are sequential-frame **non-camera-automation** editor/Reference paths;
`--no-ui` means their window is hidden and UI draw commands suppressed, not that editor commands/publications
are bypassed. Room bound pose is **(8,6.2,−5.2)**, forward **(−0.974426,−0.087156,0.207120)**, projection
Y scale **2.414213** (45° source FOV). Material changes RoomPlaster baseColorFactor
**[0.6,0.58,0.55,1]→[0.3,0.58,0.55,1]**. Geometry changes the mesh node translation
**[0,0,0]→[0.5,0,0]** through begin/commit inspector commands; this is an actual world-geometry change,
not a fabricated revision or a changed file.

The Sponza camera test starts with the **actual bound document camera**
**(10.360130,5.722083,4.936913)**, forward **(−0.933316,0.012685,−0.358833)**, projection Y **3.171595**;
the frame-40 cut changes to the bound room/cloister pose above. The independent correct camera control
uses ordinary **`--automation=rt-sponza-cloister`** startup. These are combined pose/projection changes;
projection/FOV-only changes are **not separately validated** by this task.

The light case uses one scripted analytic point at A **(4.5,6.2,−9)**, B **(11.5,6.2,−9)**, intensity **40**,
range **7**, color **(1,0.97,0.92)**; **one light before and after the move**, zero after off. Fixed automation
camera **(8,6.2,−5.2), yaw168°, pitch−5°**, dt **1/60**. A ends at **0.5 s**, B ends at **1.0 s**. The
request log precedes the effective uploaded-key frame by one frame: B request time **0.500000**, effective
key/reset time **0.516667**, **host32/render33**; off request **1.000000**, key/reset **1.016667**,
**host62/render63**. No same-frame upload assumption or hidden synchronization is introduced.

Fresh 128-spp controls pin `MGIP_LIGHT_STATE=A|B|off`, load the task-owned modified room copies, or use the
normal fixed-camera automation. Each captures only its own final HDR image, with explicit sample budget,
scene hash, camera and actual revision log. The five 32-spp controls repeat those appropriate final states
with `--pt-ref-samples=32`. Canonical reference hashes are recorded for preservation, not compared against
changed scene states; no reference regeneration command was run.

### Measured epochs, stop conditions and GPU-output controls

| mutation / state | first effective host / render | observed counts | after-target dispatch-free frames | current-state final image |
|---|---|---|---:|---|
| material commit | **40 / 41**, generation **2→3** | **128→32→64→96→128** | **26** | exact fresh 128-spp material control |
| node-geometry translation | **40 / 41**, generation **2→3** | same | **26** | exact fresh 128-spp geometry control |
| camera cut | **40 / 41**, generation remains **2** | same | **26** | exact fresh 128-spp fixed-camera control |
| initial effective light A | **1 / 2**, new uploaded key/camera state | **32(previous startup epoch)→32→64→96→128** | **27** | exact fresh pinned A control |
| light A→B, count1→1 | **32 / 33** | **128→32→64→96→128** | **26** | exact fresh pinned B control |
| light off, count1→0 | **62 / 63** | same | **24** | exact fresh off control |

For every tested post-change epoch the encoded first-sample values are **0,32,64,96**, overwrite flags
**1,0,0,0**. Fixed output intervals are byte-identical after reaching 128; material/geometry/camera before
images **30…40** are also frozen. Light A **20…30**, B **40…60**, off **70…89** remain fixed independently.
State-machine tests call the actual `ReferencePathTracer.cpp` for five synthetic revision epochs and stop/
blend invariants (**166 checks / 0 failures**); those synthetic revisions do not count as runtime mutations.

| actual first reset output | independent fresh control budget | byte comparison |
|---|---:|---|
| material sample **41** | **32 spp** | **identical** |
| geometry sample **41** | **32 spp** | **identical** |
| camera sample **41** | **32 spp** | **identical** |
| B-light sample **33** | **32 spp** | **identical** |
| off sample **63** | **32 spp** | **identical** |

No fitted exposure, normalization, tolerance widening or tonemap conversion is used for either set of
comparisons: raw RGB PFM bytes match. These controls establish sample-epoch restart/overwrite for the tested
states, **not unbiased BRDF/transport truth** (both use the current reference estimator).

### Retractions, acquisition corrections and preserved failures

**Retract the older unqualified “light/scene changes reset Reference” completeness claim** carried from
002's P1 entry. It covered counts/source light properties/publication generation, but did not cover the
actual same-count scripted light movement. Before T007's correction, B's uploaded key changes but its
revision/count do not; stable sample **50** is still A's image. This run isolates that dependency and adds
only the missing actual-content key. Material/geometry/camera already restarted before the key fix; their
pre-fix final images also match the corrected fresh controls. No physical light-estimator or denoiser cause
is inferred from the stale-image error.

**Correct the camera acquisition model, rather than weakening byte equality.** The first “set free camera
at frame0” Sponza control kept a different bound reference-sampling state: it differs from the intended final
view in **6,219,587 / 6,220,800 RGB channels**, max absolute RGB **10.66813660**. Its source/getter `SeqState`
reported the requested free-camera pose but was not a bound-uniform certificate. The corrected independent
control uses normal fixed-camera automation and the final `RefAccum` log records the actual bound values.
It matches both pre-fix and post-fix camera-cut final images exactly. The original control remains
**`INVALID_CONTROL`**, not a renderer failure or accepted reference.

This also **withdraws any interpretation of T006's source/free-camera getter (8,1.5,0) as independently
verified pass-bound camera data**. T006 explicitly distinguished frame-start state from output state, and
its measured output curves remain intact; it did not read bound camera uniforms for that initial pose.
T007 measures the actual Reference-bound Sponza document camera above. It does **not** retrospectively assert
that T006's realtime GPU used exactly the same numerical document camera.

The first T007 CPU audit itself asserted the unsupported initial bound camera **(8,1.5,0)** and failed;
`reference-analysis-console.log`, `analyze-reference-initial-rejected.py` and
`reference-analysis-initial-rejected/` are retained. The corrected audit requires an actual changed bound
pose and the exact final pose/control image, with no numerical tolerance change; it passes all required
criteria. A separate evidence-only original-contract extraction added one extra trailing newline and failed
its stored-SHA assertion; corrected extraction exactly matches the pre-task hash
(`archive-prefix-correction.txt`). Neither helper correction changed source rendering, input bytes or gates.

Failure frames/logs remain explicit: **`before/light/frames/frame_00050.pfm`**, together with the before A/B
state window and actual key/revision log, is the failed stale-B reference; independent B controls are kept
beside the after suite. The initial invalid camera control is retained under `before/control-camera/`.
All **397** actual PFMs remain archived and hash-checked. There are **no final required reference, image,
build or guard failures** and no unfinished source experiment.

### Final guards, preservation and scope

| guard | measured result |
|---|---|
| fresh pre-change and final post-change full effect | **12/12**, `VERDICT: PASS`, exit **0**; startup guard PASS |
| standalone furnace in both sweeps | **4 PASS + 2 expected diagnostics** |
| boundary / framework / source guards | **3/3 / 126 checks, 0 failures / 5/5** |
| existing CPU tooling guards | **13/13** |
| actual ReferenceAccumulatorState CPU path | **166/0** |
| Ninja Release / Ninja Debug / Xcode Debug | **exit0 / 0 / 0** in both sweeps |
| final ordinary renderer images vs T002 | **9/9 PFM hashes identical** |
| preservation | **643** protected non-target original files; **53 assets / 17 reference-directory inputs / 115 T002 frozen artifacts** unchanged; index/resource status intact |

Only the reference revision/logging code in renderer, the completed small editor mutation hook, and task/
quickstart/signal-contract/evidence documents changed. Existing unrelated tracked/untracked user work is
preserved. No public/native RHI escape, hidden ordinary-submit synchronization, global lock, early release,
resource reuse, shader binding/reflection, workaround or lighting/default-budget change was introduced.
No backend README or pipeline mapping change is required. No staging or commit was done. Task helpers,
controls, captures and logs stay under `/tmp/hybridrt003/`; normal outputs stay in the existing build trees.

T007 covers the stated representative in-memory material, node-transform geometry, camera pose/projection
cut and analytic-light content changes and fixed requested-spp completion. It does **not** exhaust all
projection/FOV-only, texture-readiness, diagnostic/configuration/target combinations, validate realtime GPU
history alpha, establish fresh canonical PT convergence, or close estimator/performance parity. T008's
historical **147-frame** RTGI recovery and **SC-02 ≤73** remain unmeasured/unchanged; no mesh-emitter realtime
result is inferred. Metal alone was run; Vulkan remains unrun (KosmicKrisp1.3/no-ray-query), D3D12 unrun
without Windows. T008 is next.

## T008 — Analytic-light baseline remeasured; dynamic acceptance remains BLOCKED (2026-12-09 UTC)

**Measurements first:** existing `tools/rtgi_light_events.py` reports switch-off recovery **146 nominal
frames** into its **1.00%** stable-segment band. Independent **two-sided ±1% first-entry and stay-to-end**
checks select the same sample: requested **206**, actual dump **205**. The original nominal **73-frame**
checkpoint (requested133 / actual132) still has **+8.76881%** excess over the pinned RT-off level. Thus
**146 > 73**, not SC-02 PASS. The historical report recomputes to **147** under its own saved convention;
this is a current-build remeasurement, **not** a one-frame optimization claim.

Steady-state maximum absolute regional linear-mean errors are **A 8.15310% / B 14.89456% / off 0.31009%**,
all within the existing **15%** gate. Replay is byte-identical. Accordingly the old tool prints
**`VERDICT: PASS`, exit0**, but that verdict checks **parity + replay only**, not recovery or the **≤73**
target. The independent task audit remains **`BLOCKED`, exit1**. Ordinary static/contract/build guards are
separately green. **Decision: retain T008 unchecked**, as required by the hard ≤73 rule; do not advance to
T009/T010/T011 or change a cache/denoiser/default to force a result in this iteration.

**Onset limitation:** the old **0-frame** B-onset result is **not a valid new-position turn-on measurement**:
its threshold is already satisfied in state A. An independently PT-defined positive-difference bounding box
and a separate **4,149-pixel** sparse-mask diagnostic do not establish an increasing RT A→B signal either;
onset remains **N/A** rather than selecting further ROIs to obtain a favorable delay. No current stage/root
cause is attributed without the T010 ablations. No renderer, shader, RHI, instrument source or threshold
was changed; only task/quickstart/evidence documentation changes.

### Evidence identity and actual inputs

Evidence ID/root: **`T008_20261210_041131`**, **`/tmp/hybridrt003/T008_20261210_041131/`**. Local directory stamp;
run logs record UTC. Root `run.txt`, `captures.txt`, `metrics.json`, `summary.txt`, `audit-events.py` and
`verify-final.py` preserve the blocked result and healthy ordinary guards as distinct statuses.

Host: **Apple M3 Ultra, 60 GPU cores, Metal 4, arm64, macOS 27.3 (26C5056a), Xcode 27.2 (27B52), SDK27.2**.
Actual event binary SHA-256 is consistently
**`0e1274559de848deed38d401cebc8347d9c0b340b752bf77e93d96aa0d0132e4`** across all measurement invocations.
Dirty HEAD remains `b86b92e`; clean HEAD cannot reproduce the existing implementation. Original diagnostic/
reference/quality override environment was empty. No new Metal API validation or performance claim is made.

| artifact | role |
|---|---|
| `acceptance.txt`, `metric-audit-predeclaration.txt` | predeclared original-profile measurement, timing/domain/onset/control audits and unchanged73 target |
| `green-gates/`, `final-gates/` | fresh before/after ordinary effect/build/furnace/boundary/framework guards, PASS |
| `event/report.json`, `tool-console.log`, `tool.rc` | actual unchanged instrument report and parity/replay-only PASS, not SC-02 acceptance |
| `event/capture-runs/<tag>/` | every logical sample's exact requested args/env/binary/scene/sample/frame/hash and native-vs-reuse provenance, core triplet/log |
| `continuous/`, `continuous-equivalence.json`, `reuse-map.json` | actual continuous Metal readbacks; exact independently checked frame mapping and raw image provenance |
| `event-audit/` | independent raw-float recomputation, actual frame IDs, signed regional bias, three recovery definitions, saved curves/hashes and failure-frame links |
| `steady-long/` | **3** additional independent pinned RT runs at hold300, diagnostics only; original hold120 target not replaced |
| `historical-147-report.json`, `historical-audit.json` | copied historical report, unchanged old-target hashes and exact CPU recomputation of147; not current backend results |
| `rising-mask-predeclaration.txt`, `rising-mask/` | independent additional sparse mask, failed onset precondition and full per-frame values, retained as N/A |
| `workspace-preservation.json`, `originals/`, source/checksum manifests | unchanged implementation/tool/user diff/index/resources/input identities and T008-only blocked annotation |

The legacy event profile is intentionally preserved, **not** silently changed to the ordinary harness's
IBL-on profile:

- Scene **`tests/assets/emitter_room/emitter_room.gltf`**, unchanged closed room with its fixed emissive panel;
  the scripted changing light is **one analytic point light**, not an emissive mesh.
- **1920×1080**, `rt-sponza-cloister`, camera **(8,6.2,−5.2), yaw168°, pitch−5°**, fixed dt **1/60**;
  warmup/motion **2/1**. This automation pose is static, not motion/disocclusion recovery.
- Script **A until0.50s, B until1.00s, then off**. A **(4.5,6.2,−9)**, B **(11.5,6.2,−9)**,
  intensity **40**, range **7**, color **(1,0.97,0.92)**. `--with-test-lights` enables the existing scripted
  single-light path; it is not the128-random-light scene.
- RT **Step8**, current source/default **8 vertices, scale1.0, preset4 diffuse+4 reflection rays where
  enabled**, no estimator/history overrides. Original pinned RT hold **120** writes actual frame **122**;
  original pinned PT hold **300**, target **128 spp / 32-sample blocks / 8 vertices**, writes **302**.
- **No `--ibl` is added**, following this existing instrument. Both current paths honor their present
  feature gates. Canonical references are only catalog-hashed for preservation, not compared to these changed
  lighting states. Fresh pinned PT target completion is verified in actual `RefAccum` logs; it is not a new
  statistical-convergence certification.

Current independent PT controls (all differ bytewise from their historical counterparts; do not assume
identical build/effective-reference conditions):

| state /128spp control | SHA-256 |
|---|---|
| A | **`208bec0a05cfe78df8d75bb2b0d0427652fb9a061ad77139115ce8cef5e34a29`** |
| B | **`93fecc4fe3423f4d1b843af9795d3ac1d56e94c53865ef1c8e7381d2098bf836`** |
| off | **`fa0b445596b6e805c1bf66667af45b29a285c741c840a4f795c19a6d1edc45bd`** |

Current pinned RT hashes also differ from the historical files. Therefore **147→146 is not a controlled
before/after renderer improvement**, and no normalized speedup or stage cause is claimed.

### Commands and capture-logistics equivalence

From the worktree root, with **new** output names on reproduction:

```sh
E=/tmp/hybridrt003/T008_20261210_041131
bash "$E/green-gates/run-gates.sh"
bash "$E/run-events.sh"
# The original, unchanged tool call:
python3 tools/rtgi_light_events.py --demo "$E/demo-evidence-proxy" \
  --step 8 --spp 128 --window-after-off 186 --out "$E/event"
# Existing continuous-readback candidate, accepted only after independent raw equality:
python3 "$E/capture-continuous.py"
python3 "$E/run-steady-checks.py"
python3 "$E/audit-events.py"           # exit1: correct recorded dynamic blockage, not infrastructure failure
python3 "$E/audit-rising-mask.py"      # diagnostic condition fails; recorded N/A, no latency fabricated
bash "$E/run-end-green.sh"
python3 "$E/verify-final.py"           # validates BLOCKED + unchanged source + healthy ordinary guards
```

The original tool's fresh independent-prefix run was preserved. The evidence-only proxy forwards identical
native argv/env and adds only the existing **read-only `MGIP_CAM_TRACE` / PT `MGIP_REF_REVISION_TRACE`** logs;
`tools/rtgi_light_events.py` itself is byte-identical to its pre-task snapshot. All actual native runs exit0.
The proxy does not reset a history, change lighting, add IBL, alter a frame budget or fabricate PFM data.

The independent launch workload grows with the requested prefix length. To finish the complete window
without changing the estimator or metrics, an explicitly predeclared **capture-reuse candidate** used the
already-existing `MGIP_SEQ_DUMP` path. Future **owned** proxy launches were paused **between** app processes;
no user process was killed. Actual continuous command/profile is in `continuous/run.txt`: same fixed scene,
event, camera, dt, light/ray/default flags, warmup2/motion1, hold260, existing sequence samples **host0…260**,
normal source-app exit0. This candidate is not another backend or a performance optimization claim.

Acceptance was **zero byte tolerance** at a single integer frame mapping: every one of **88/88 independently
rendered requested22…109** PFM files equals continuous **host=requested+1**. No fitted exposure, pixel
interpolation or favorable subset was used. After that proof, **133** later logical samples are exact copies
of those actual Metal GPU readbacks, explicitly **`GPU_CAPTURE_REUSED`** with original native source log,
host frame and SHA-256. Their wrapper exit0 is **not** a new native-app exit; no fake `FRAME_DUMP` or event
logs are synthesized. Requested native commands are marked as requests, not claimed executed in those cases.

Three late requested checkpoints **133 (off+73),207 (historic off+147),245 (end)** still launch fresh
independent apps and match their mapped continuous images exactly. The original frame33 replay also remains
an actual independent native invocation and is byte-identical. Counts are:

- **231 logical tool samples** =224 sequence frames +6 pinned states +1 replay.
- **98 original independent native invocations +1 full continuous native invocation**; **133 reused real GPU
  samples**, not133 extra apps.
- **3** later pinned RT hold300 native checks: **102 actual measurement app invocations** total, each with
  its own native evidence triplet. Ordinary guard-sweep apps are counted separately.

The original tool main computes its full report from these verified exact files. `event-audit/image-hashes.json`
rehashes all **234** logical/extra-long output files, and the source map checks all **224** referenced continuous
images. Initial unused warmup images in the full continuous capture are not passed off as valid scene metrics.
The source/tool/thresholds are unchanged; only capture/logging/copy logistics differ and are validated against
actual independent renders across the full timeline.

### Precise frame, domain and ROI definitions

**Current frame-index correction, verified from every independent `FRAME_DUMP`:** the existing helper sets
`hold = requested−warmup−motion`, while the actual final frame is `warmup+motion+hold−1`.
Thus requested **22…245** corresponds to actual dump **21…244**. Reused samples inherit this only through the
exact independent prefix/checkpoint mapping, not through fabricated marker text. Preserve both coordinates.

The original recovery index remains **146 in its requested-label convention**, keeping the historical
algorithm visible. The corresponding actual dump is **205**, i.e. **145 after request frame60**. A one-frame
uploaded-input latency would yield144 relative to expected uploaded frame61, but that last quantity is only
a source-path expectation here, **not a new GPU content-counter measurement**. **None approaches73**, and
no favorable coordinate is substituted as an SC-02 pass. Historical files lack the same complete marker
provenance, so their old labels are not retroactively rewritten as newly observed actual frame IDs.

Despite the module prose, original parity is **max absolute A/B regional raw linear-mean RT/PT error ≤15%**,
not display-p50/near-black. Original recovery uses a **pinned RT-off** target, not PT, and its first one-sided
upper crossing; the audit also checks fixed **two-sided ±1%** first/stay-to-end without replacing the target.
No ACES or PNG is used for those linear means. Display-mapped PT differences only define independent
localization masks as declared; they are not mixed into the HDR temporal values.

Recorded ROI stops can exceed the extent; the original NumPy slice clipped them implicitly. Exact effective
bounds are **y0,x0,y1,x1**, top-left after PFM flip, half-open:

| ROI | actual effective bounds / meaning |
|---|---|
| A | **[41,1774,832,1920)**; original recorded x1=1931 |
| B | **[0,79,1080,1920)**; original recorded y1=1091,x1=1931; most of the image, not an isolated new-light footprint |
| “control” | **[840,160,960,320)**; least-changing PT patch, not actually unlit/unchanged during the event |
| frozen historical A ROI | clips to the **same A bounds** here; its independent strict1% curve also yields146 |

The stable pre-event segment gives maximum frame-to-frame A variation **0.00841289%**;
`max(3×variation,1%)` is **1.00%**, not a widened band. The authoritative ≤73 target stays in `spec.md` unchanged.

### Current raw curves, bias, and unavailable onset

| state | signed A-region RT/PT mean error | signed B-region error | original max-absolute gate |
|---|---:|---:|---|
| A | **−0.29740%** | **−8.15310%** | **8.15310%**, PASS ≤15 |
| B | **+0.98213%** | **−14.89456%** | **14.89456%**, PASS ≤15 |
| off | **+0.20363%** | **+0.31009%** | **0.31009%**, PASS ≤15 |

Original pinned RT-off A target: **0.0704363808**. Current excess after removal is still large at the required
checkpoint; all original transition/failure frames remain archived:

| requested label / actual dump | A-region mean | excess vs pinned RT-off |
|---|---:|---:|
| 60 /59 | **0.14764351** | **+109.61257%** (request has not yet affected this readback) |
| 62 /61 | **0.10988960** | **+56.01255%** |
| 100 /99 | **0.08562163** | **+21.55882%** |
| **133 /132 (original off+73 checkpoint)** | **0.07661282** | **+8.76881%**, FAIL1% |
| 160 /159 | **0.07320665** | **+3.93301%** |
| 205 /204 | **0.07114984** | **+1.01291%**, still outside1% |
| **206 /205** | **0.07112966** | **+0.98427%**, first crossing |
| 207 /206 | **0.07111111** | **+0.95793%** |
| 245 /244 | **0.07066080** | **+0.31861%** |

The first one-sided crossing, fixed two-sided ±1% first crossing, fixed two-sided ±1% stay-through-end,
and exact historical-ROI strict curve all choose requested **206**, recovery **146**. Longer pinned RT
hold300 (actual frame302) differs from the original hold120 (frame122) by at most **0.08214%** on required
A/B regions (**0.11192%** including the diagnostic control); these are reported as target-stability checks,
**not replacement targets chosen to shorten recovery**.

**Retract the unqualified “onset0 means immediate new-position light” reading** carried from the older
report. Current B ROI already has RT A mean **0.22769552** versus RT B **0.11488674**, so the condition
`sequence_B >=0.95*steady_B` is satisfied **before the move**. The old147 report has the same invalid
precondition (A **0.22790875**, B **0.11435728**); the onset0 algorithmic number is preserved but cannot
prove turn-on.

A predeclared independent **PT_B−PT_A top99.8% bounding rectangle** did not yield an increasing RT
region, so the first audit retains its diagnostic as **N/A**. A separately predeclared **sparse** mask of
positive PT display-luma difference ≥its99.8 percentile uses **4,149 fixed pixels**, no event-series fitting.
On those pixels RT A mean is **0.09610914**, RT B **0.09547320**: still **not an increasing transition**.
The positivity guard correctly rejects the95%-rise calculation; no onset delay is fabricated and no further
ROI search is performed to force an acceptable result. This does **not** prove B never lights anywhere;
it bounds what these specified metrics can establish and is another reason T008 remains open.

**Retract the unqualified old-position “no ghost /−0.2% residual” interpretation.** The original residual
metric normalizes to OLD A, not the new B steady state, and its nominal window can include a pre-upload
A frame. The current original metric is **−0.13097%**, but after actual frame31 the old A ROI is still
**+16.56138% above its new B steady value**, falling only to **+13.37430% at frame36**. Relative to the full
A→B level change, normalized retained output is **4.88875%→3.94796%** over those frames. These are output
transition measurements, not an additive energy/lane decomposition or a stage cause.

The supposed no-change control moves by **27.76999%** during this sequence, confirming it is **invalid as
an unaffected drift control** in the closed lit room. The old report already measured a similarly global
response; no new renderer drift is diagnosed from it.

### Historical provenance, retained failures and final decision

`historical-audit.json` recomputes old147 from the unchanged report: one-sided first, two-sided1% first and
stay-to-end all give **147**, with old band **1.00%**. It also records that old B maximum parity
**15.28678% exceeded15** and old B onset was already true before movement. Historical frames/targets remain
read-only; that report is not retroactively called a current green result. Current PT and RT files differ
from the historical hash identities, and old complete build/default identities are unavailable. Therefore
current146 versus old147 is **not a confirmed optimization**, and no old cache/denoiser explanation is
promoted to a new current root cause without ablations. This iteration does **not** perform T010 attribution
or T011 correction, nor an emissive-mesh event from T009.

Dynamic failure evidence: **`event/seq_0133.pfm`** (actual132, +8.76881% at the nominal73 checkpoint),
`seq_0205.pfm` (actual204, still +1.01291%), first accepted `seq_0206.pfm`, later/end frames and all raw
logical samples remain under this evidence root. `event-audit/failure-frames/` links the key files. Original
and supplemental onset metrics preserve N/A rather than passing by omission. No required ordinary smoke,
build or contract guard fails, and no unfinished source experiment exists to revert.

No product/default decision was needed: **146>73 directly requires leaving the task open under the user's
hard rule**, and missing onset evidence is not excused. No decider was asked to waive a threshold or redefine
success. Capture reuse was accepted only after measured zero-tolerance equality; it changes logistics,
not image quality or project acceptance. **T008 remains unchecked with measured blockers in its task line.**

| ordinary healthy guard, before and final | result |
|---|---|
| effect regression / startup | **12/12**, `VERDICT: PASS`, exit0; normal scene-load guard PASS |
| standalone furnace | **4 PASS + 2 expected diagnostics** |
| RHI boundary / framework / source diagnostic guard | **3/3 /126 checks,0failures /5/5** |
| existing CPU tool contracts | **13/13** |
| Ninja Release / Ninja Debug / Xcode Debug | **exit0 /0 /0** |
| final standard images vs T002 | **9/9 PFM hashes identical** |
| preservation | **646** protected original files, original tracked diff/index/resource status, **53 assets /17 reference-directory inputs /115 frozen T002 artifacts** unchanged |

Only task/quickstart/evidence documents change. All renderer, shader, RHI, light-event instrument, scene/
material/geometry inputs and user source modifications remain untouched. No native escape, implicit sync,
new lock/fallback/resource lifetime or ABI/reflection/workaround change was introduced. No staging/commit
or generated source artifact was added; all diagnostics, proxies, actual images, reuse maps and logs stay in
`/tmp/hybridrt003/`, existing builds in ignored trees. No backend README update is needed.

Platform coverage remains **Metal only**. Vulkan is unrun (carried KosmicKrisp1.3/no-ray-query blocker),
D3D12 unrun without Windows. No performance, new PT statistical convergence, camera-motion recovery,
emissive-mesh response or current per-stage diagnosis is claimed. **SC-02 remains open at the unchanged
≤73-frame target; T008 is blocked rather than advanced to the next unchecked task.**

## T009 · true emissive-mesh transactions and independent PT controls — 2026-12-10

**本轮调查完成，T009 未验收/未勾选；下一项 T010，不是任务链 BLOCKED。**
Evidence ID/root：**`T009_20261210_100023`**，`/tmp/hybridrt003/T009_20261210_100023/`。
私有 `run.txt`、汇总 `captures.txt`、`metrics.json`、子运行元数据、`acceptance.txt`、全部真实 PFM/日志、
workspace/source 快照均保留，不复用旧目录。完整协议与额外说明见该目录 `verification-section.md`。

**执行规则更正：**上一节 T008 的结尾把146>73当成不推进后继的理由。按用户最新 rule10，这不是链阻塞：
保留 T008 的146帧、N/A onset、≤73不变与未勾选，本轮执行 T009，再按依赖继续 T010。撤回的是旧执行规则
解读，不是旧失败数值；没有把失败勾成通过。只做 T009 用例/列表/变换/PT核对，未运行 T010 分项 ablation，
未做 T011 缓存、历史、shader ABI 或估计器修复，也无性能优化结论。

### T009-E01 · 实现范围与重现命令

- 新增 `tools/rtgi_emissive_mesh_fixture.py` 与8个CPU-only合同。仅在全新 `/tmp` 目录生成原房间的副本；
  保留原 primitive winding/indices/materials，拆为 room node0/mesh0 与 panel node1/mesh1/material1。
  房间1200triangles，panel128triangles。A panel bounds `[7,5.19999981,-8.19999981]…[9,7.19999981,-8.19999981]`；
  B 只平移 panel +2mX，off 保持B几何只把 emissionRGB改0。另有B-baked，仅烘焙panel顶点为同一世界三角形，
  房间不动。CPU float32等价核对不是后端证据。原资产、`resources/`、mirror和canonical references只读。
- `app/MinimalLatestApp.h`：`MGIP_EMISSIVE_MESH_SCRIPT=60,140` 通过正常 inspector begin/commit 与 scene
  publication 改节点平移、材质发光；校验固定双节点文档，拒绝与解析灯 `MGIP_LIGHT_SCRIPT/STATE` 混用，
  不保存、不强制revision/reset、不改普通帧同步。现有 capture-only recording-worker wait 没有扩大到正常路径。
- `render/RenderDevice.cpp`：`MGIP_EMISSIVE_MESH_TRACE` 只读记录实际 frame material lease 的 publication、
  material/luminous-material数与发光RGB；旧“harness不能动画mesh”的注释已更正为解析灯与真实mesh路径独立，
  **不能追溯把T008称作mesh运动**。
- `render/scene/GPUGeometryMaterialDB.cpp`：同flag记录CPU instance/triangle/emission/world translation与arena offset。
  不改表布局、packing、GPU资源分配/复用/retirement、barrier或native API。新增的仅是测试控制与只读观测。

实际完整argv/env、相机、binary/scene/参考SHA-256及采样预算在每个子目录的3份元数据中；执行入口：

```sh
python3 tools/rtgi_emissive_mesh_fixture.py --out "$E/reproduced-inputs"
python3 tools/test_rtgi_emissive_mesh_fixture.py
python3 "$E/run-static-controls.py" initial-controls --wait-baseline
(cd build-macos-xcode26 && ninja -f build-Release.ninja Demo:Release)
python3 "$E/run-static-controls.py" final-controls
python3 "$E/run-mesh-events.py"
python3 "$E/run-extra-controls.py"       # B32成功；API probe native-6，失败终止runner并完整保留
python3 "$E/control-api-baseline.py"    # audit0确认两个baseline native-6，不是validation PASS
python3 "$E/audit-mesh-case.py"         # 预期exit1，世界空间控制FAIL
python3 "$E/run-visible-events.py"
python3 "$E/audit-visible.py"           # 预期exit1，Reference可见发光FAIL
bash "$E/baseline/run-gates.sh"
bash "$E/run-final-gates.sh"
bash "$E/end-green/run-gates.sh"
python3 "$E/verify-final.py"            # exit0验证“任务FAIL被保留+普通全绿”，不是T009 PASS
```

`$E` 为本节唯一 evidence root。初次证据用生成器与交付工具生成的4个fixture文件 **4/4逐字节相同**。
Host/SDK实际为Apple M3 Ultra60GPU、macOS27.3(26C5056a)、Xcode27.2(27B52)/SDK27.2、arm64 Metal4；
构建目录26/27不代表实际SDK。见 `environment.txt`。before Release SHA256
`0e1274559de848deed38d401cebc8347d9c0b340b752bf77e93d96aa0d0132e4`；after Release
`f99af3a8f50c166059002bf97033bc76acc4eef7a59c00b5dd2df8130ecf0ae6`，图像相等不代表二进制相等。

### T009-E02 · 真实事务、独立PT及失败的世界空间控制

Receiver控制机位为正常automation的 **(8,6.2,-5.2),yaw168,pitch−5**，1920×1080、noIBL/no-test-lights，
真实local/point/spot均0。Reference **512spp/32block/8vertices**，fresh控制warmup4/motion2/hold64。
Step8 **8vertices/scale1/preset4+4**，warmup2/motion1/hold400；host60移动、140熄灭。
Reference/RT各 **321 PFM，capture samples40…360**；另有fresh pinned RT A/B/off，各hold240。

| 实际观测 | A | B | off |
|---|---:|---:|---:|
| publication generation | 2 | 3 | 4 |
| frame lease材料/发光材料数 | 2/1 | 2/1 | 2/0 |
| folded panel emissionRGB | (8,7.6,6.8) | (8,7.6,6.8) | (0,0,0) |
| room instance0 translation | (0,0,0) | (0,0,0) | (0,0,0) |
| panel instance1 translation | (0,0,0) | (2,0,0) | (2,0,0) |
| geometry-valid实例/emitter-list数 | 2/1 | 2/1 | 2/0 |

两个模式的 `SceneRT` 均成功rebuild/draws2。上述表是CPU/recording证据，**没有声称直接读回GPU表字节**。
Reference每个epoch分别达到512后dispatch0；首次B/off编码 `first_sample0,overwrite1,restart1,after32`，
`before512` 是上一epoch计数，不是继续混合。请求source-host60/140实际记录render61/141；dump在事件前，
**首个B输出sample61与fresh B32逐字节相同**，首个off sample141为黑色。不要把sample+1当输出render帧，
不要套用T008 CLI的f−1，也不拿 `SeqState` getter代替实际bound-camera `RefAccum`。
稳定 **A59/B139/off360** 与独立same-encoding fresh PT512 **3/3逐字节相同**；只读观测改动前后
A/B/off/B-baked四组PT **4/4逐字节相同**。这些仅证明acquisition/epoch正确，不证明物理表示正确。

**node-B与世界三角形等价的B-baked独立PT控制失败，不能被same-encoding一致掩盖：**

| PT512线性luma | 全图mean | top | middle | bottom |
|---|---:|---:|---:|---:|
| node-B | 0.08170077584 | 0.08400036108 | 0.08553426048 | 0.07556770597 |
| B-baked | 0.06653193984 | 0.06833578447 | 0.06936335278 | 0.06189668226 |
| signed difference | **+22.79933%** | **+22.92295%** | **+23.31333%** | **+22.08684%** |

预声明的 **±1% fixture表示数值检查**四列均失败；它不是放宽/替换任何spec gate。
**6,220,800/6,220,800 RGB channels不同**，maxRGBabs **0.03216552734**，RGB MAE **0.01466998471**。
两版二进制给出完全相同失败，见 `initial-physical-control-metrics.json`、`mesh-audit/metrics.json`、
contact sheet、独立PT原图和 `mesh-audit/failure-frames/`。CPU world translation正确不能证明每个shader消费者
都应用了它；本轮不patch变换/NEE生产者、不发布缓存或历史阶段根因。

Pinned RT A/B均值 **0.08169796620/0.08210353630** 对应same-encoding node-PT偏差仅 **+0.59590/+0.49297%**，
但不抵消上述物理控制失败。RT off **0.00064638136** 而PT0，对PT0的相对百分比保留N/A。
Receiver scene-edit off曲线首次保持在pinned off±**0.00081457155Lo** 内为 **sample286**（request140后146samples），
end360为 **0.00071926699**。该诊断带是 **B-off幅度的1%**，不是T008的off-relative1%，不是SC-02验收；
数字同为146不代表跨profile相等、优化或某一滞留阶段。物理new-position onset因空间控制失败保持 **N/A**。

### T009-E03 · 可见面板的真实GPU移动，以及Reference可见发光失败

原receiver机位 **不直接看见panel**，不能当可见发光几何证据。未丢弃旧失败，另在正常editor/noautomation、
noUI/hidden做正视机位：source-host0相机 **(9,6.2,-4.2),yaw−90,pitch0**。Reference实际bound camera/forward
(0,0,−1)、projY2.414213、1920×1080与512spp完成均有 `RefAccum`。Reference/Step8各 **181 PFM，samples40…220**，
同样60/140事务。这不是T006的可见UI覆盖，也不做性能比较（无automation的dt随wall time变化）。

新增acceptance在这两次capture **之前** 声明：`minRGB>2Lo` 在A/B各>1000像素、off为0；世界几何投影应位移约
651.838px，数值容差2px。**失败后未改mask、阈值或换有利ROI。**

| raw-HDR结果，samples59/139/220 | A | B | off |
|---|---:|---:|---:|
| RT minRGB>2Lo像素 | **425,104** | **425,104** | **0** |
| RT bbox [x0,y0,x1,y1),half-open | [308,214,960,866) | [960,214,1612,866) | none |
| RT质心 | (633.5,539.5) | (1285.5,539.5) | none |
| RT maxRGB Lo | 8 | 8 | 0.08282471 |
| **Reference minRGB>2Lo像素** | **0 FAIL** | **0 FAIL** | 0 |
| Reference全图maxRGB Lo | **0.39428711** | **0.43334961** | 0 |

实时亮面板真实移动 **(652,0)px**（距投影0.162px），off后发光消失、mesh仍保留，确非CPU flag或解析点灯替身。
但Reference相同实际相机把面板显示为暗面而非亮发光面，另一个预声明检查也失败。**不称正确PT、不把全图
当all-miss，也不据此声称已确认某个shader gate、绑定、cache或denoiser根因。** 未做shader修复；后续需要
资源/primary-hit/发光路径取证。`visible-audit/metrics.json` 保留 **FAIL_REFERENCE_PRIMARY_VISIBILITY**、362原图哈希、
全部mask/帧。contact sheet只是显示，不替代线性PFM。首版assert失败日志/脚本另存，最终audit只是把同一失败序列化
并继续收集RT结果，非放宽PASS。初稿对 `seq_*` 命名、输出frame+1及before0的预设亦未用作证据；已按真实
`frame_NNNNN`、RefAccum与fresh32原图纠正，原稿保留。没有改原始像素或错误地将before512视为混合失败。

### T009-E04 · Metal API validation失败，变更前原房间亦复现

额外128spp事件probe在plain Mach-O Demo启动前设置 `MTL_DEBUG_LAYER=1`（不是app bundle需用open的情形），
实际启用日志、完整argv/env/scene/binary hash在 `api-validation/`。原生 **SIGABRT exit−6**，无PFM，
在事件和Reference dispatch之前的首个indexed raster draw：

```text
Metal API Validation Enabled
-[MTL4DebugRenderCommandEncoder drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferLength:instanceCount:baseVertex:baseInstance:]:1078: failed assertion `Render Command Encoder Draw Indexed Primitives Validation
Fragment Function(fragmentMain_variant_0): texture binding at index 0 for inTextureResources_1 was never set.
```

失败frame记 **N/A（startup首draw，尚未到source-host60/140）**，不把requested相机/128spp称为已bound/完成。
两个独立控制用归档的 **变更前0e127…二进制**、同API validation分别运行 **原始只读room** 和 **新双节点A**，
都复现同一texture0 assertion、native−6、无PFM。故此失败在新hook和fixture之外也成立，不冒称本轮新增回归；
仍未修复。未关闭validation、放宽guard或静默补dummy/fallback。**Shader validation未运行**。
原日志见 `api-before-original-room/`、`api-before-two-node-fixture/`、`api-before-controls.json`。
**普通default-env回归绿，不等于Metal API validation绿或backend complete。**

### T009-E05 · 收尾全绿、完整性与结论

三次完整普通healthy sweep（`baseline/`、root post-instrumentation、所有新capture之后的 `end-green/`）：

| 普通guard（不是API-validation通过声明） | 结果 |
|---|---|
| fresh RUN_DIR `bash tools/rt_effect_regression.sh` / default scene load | **12/12，VERDICT: PASS**，exit0 / PASS |
| standalone `bash tools/run_rtgi_furnace.sh all` | **4 PASS + 2 expected diagnostics**，exit0 |
| `python3 tools/check_rhi_boundary.py --root .` | **3/3**，exit0 |
| framework / source-signal / existing CPU effect contracts | **126/0 /5/5 /13/13** |
| 新CPU fixture / 既有switch contracts | **8/8 /10/10**（CPU-only） |
| `(cd build-macos-xcode26 && ninja -f build-Release.ninja Demo:Release)` | **exit0** |
| `(cd build-macos-xcode26 && ninja -f build-Debug.ninja Demo:Debug)` | **exit0** |
| `cmake --build projects/build-macos-xcode27 --config Debug --target Demo` | **exit0** |
| final标准PFM对T002 | **9/9逐字节相同** |

本任务总计 **19真实native app调用：16成功读回、3 API-startup SIGABRT**；**1,016命名原生测量PFM**
（654receiver/control+362正视），无GPU capture reuse/CPU合成backend图。普通regression图像另计。
两个audit的image-hash清单由final verifier重新hash；失败帧包括独立PTB/bakedB、receiver61/139/141/286/360、
正视59/139/220及其原生日志。达到请求512spp不重新证明统计收敛。

保留 **642非目标原文件** 的hash；3个C++目标仅逆转本轮精确新增hook/日志和旧注释更正后 **3/3恢复原字节**，
用户原改动未覆盖。其余tracked user diff、完整index diff、原dirty resources子模块status均与快照一致；
**53asset /17reference-directory input /115frozenT002 artifacts** 不变。无resources/mirror/原room/参考写入，
无staging/commit/未知目录删除或未完成源码实验，无本任务native/capture进程遗留。仅新增2个CPU工具源码，
生成物/二进制/evidence仅在ignored build和 `/tmp`；完整性见 `workspace-preservation.json`、
`delivered-source.sha256`、`T009-source-only.patch`、`processes-final.txt`。

没有新增native逃逸、隐式同步、提前释放、GPU执行中复用、全局锁或资源分配策略；shader ABI/reflection/backend
lowering不变。已更新signal contract、quickstart、任务执行规则与证据；没有新backend-completion/README主张。
不把缺测试源的历史CTest checkout称为通过，126 framework checks仍直接编译执行。

**决策：**未做产品默认值/估计器/性能取舍或验收豁免；预声明物理/Reference控制失败直接要求T009保持开放，
不需要decider批准降低准则。image quality优先，保留世界空间控制、可见发光及既存API-validation三组失败；
T008≤73不变。**下一项T010**做分离producer/history取证，本轮不暗中完成或修复它。运行平台仅 **Metal**；
Vulkan仍为KosmicKrisp1.3/无ray-query未验证，D3D12无Windows未验证。不宣称物理mesh onset、普遍历史正确、
PT新统计收敛、跨后端parity或性能改善。
