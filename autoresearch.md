# Autoresearch: DOS combat renderer

## Active Segment 37: playable DOS rendering

The user clarified that the target is the core rendering loop, not build time.
A 10x speedup means cutting render frame time, while reaching 30 FPS on each
retail map is the nearer playable milestone. The frozen workload is the
existing production DOSBox three-map combat sweep: `sstown`, `hive1`, and
`tutorial2` at 320x240, a moving camera, active monsters, particles, and
lights. Each run collects 132, 132, and 144 measured frames respectively.
The same program and retail assets must be used in normal play.

**Primary:** `frame_suite_us`, the sum of three per-map average rendering
frame times, lower is better. Target one tenth of the new baseline.
**Playable milestone:** each map at or below 33,333 us/frame (30 FPS).
**Decomposition:** sum of world, entities, lighting, particles, blending,
sky, clear, and present across all three maps. The two preflight sweeps both
measured about 285 ms in total; `sstown` measured 116 ms and `tutorial2`
81 ms. World accounts for about 176 ms (62%) and entities about 75 ms (26%).
This separates contrasting retail scenes and directs the first experiment to
the world traversal/rasterization path, not the 0.3 ms present path.

**Guards:** each map's frame time must not regress by more than 2%; retail
captures must stay within 2% of whole-frame pixels over 2 LSB and at least
32 dB PSNR. Synthetic EFFECTS stays below 0.06% over 2 LSB and other renderer
captures retain the 2%/32 dB limits. Full 320x240 output, depth/coverage
behavior, map content, camera movement, render cadence, dynamic light counts,
model semantics, and P55C-compatible ISA are fixed. No map-name checks,
benchmark detection, temporal shortcuts, skipped frames, or gameplay changes.
Keep exact fallbacks for clipped, translucent, and unusual materials.

`autoresearch/0010-render-build.sh` builds the real executable serially to
avoid the previously observed DJGPP parallel-build hangs. `0020-render-suite.sh`
runs the existing retail sweep, emits per-map phase timings, and checks each
map's captured image against the frozen local baseline. `0030-render-checks.sh`
refreshes and gates the synthetic renderer captures. The preflight reproduced
the three scenes twice before baseline; scene ordering and measured frame
counts were stable. After baseline, freeze workload, checks, and gates. Stop at
10x, after six measured mechanisms or two hours, on three distinct
representation-level failures, or at a tooling dead end. The old build-speed
experiment is preserved separately on `autoresearch/dos-build-2026-11-08`.

## Completed Segment 32: interactive `sstown` frame time

Interactive walking reports that `sstown` remains slow, which the frozen retail
suite confirms: 131.903 ms/frame versus 95.699 ms on `hive1` and 84.654 ms on
`tutorial2`. The corrected `sstown` breakdown is 80.796 ms world, 28.210 ms
entities, 12.239 ms dynamic lights, 4.782 ms blend, and 3.388 ms particles.
Dynamic lights alone cost 80–170x the other two maps, while world remains the
largest pool. This separation is the ruler for the new segment.

The primary metric is frozen `sstown_frame_us`; first milestone is 120,000 us,
then 100,000 us and the existing 80,000 us interactive target. The unchanged
three-map suite remains the workload: `hive1_frame_us`, `tutorial2_frame_us`,
all entity/flex timings, and every existing image/functional gate are hard
secondary guards. No map-name checks, scene keys, visibility/cadence shortcuts,
resolution changes, gameplay changes, light-count reductions, or relaxed image
budgets are permitted. Optimizations must improve general renderer mechanisms
whose naturally higher coverage makes them matter more in `sstown`.

Start with exact dynamic-light transfer/setup work because its isolated 12.239
ms pool can cross the first milestone, then return to exact world kernels.
Freeze workload, captures, metrics, and gates after the Segment-32 baseline.
Stop at 80,000 us, after three distinct representation-level rejects, on user
interruption, or at a tooling dead end.

The user stopped the segment after exact dynamic-light transfer rows, cached
RGB565 source contributions, direct packed-channel saturation, and prequantized
5/6/5 contributions reduced `sstown` from 131.903 to 127.083 ms/frame. Dynamic
lights fell from 12.239 to roughly 7.4 ms without changing their count, shape,
depth behavior, color, or output. Every three-map and image gate passed. The
unverified world-packet experiment was reverted when its run was interrupted.

## Completed Segment 31: multi-map entity architecture

The three-map retail entity suite (`sstown`, `hive1`, and `tutorial2`) reduced
from 89.125 to 75.592 ms while every map and image gate passed. Retained work
rejects wholly-behind triangles before setup, expands dense connected masks to
the gate-safe 9x9 boundary, removes redundant opaque UV copies, hoists winding
state, represents affine Gouraud lighting with one intensity plane, and groups
scanlines into exact stable edge phases. Final per-map entity times are 28.210,
26.108, and 21.274 ms; tutorial2 frame time is 84.654 ms. Exact fallbacks remain
for clipping, translucency, CLUT, node overrides, shadows, and skeletal models.

## Completed Segment 30: exact world groups and diagnostic subtraction

Segment 30 retained exact four-wide same-light-cell world groups, hoisted shade
rows, coalesced uncovered coverage words, removed obsolete per-pixel magenta
accounting from world/blend/flex/particles, densely encoded microtriangle masks,
and removed a slower mesh-node AABB pre-cull. The eight-wide kernel, patched
power-of-two sampler shifts, and local flex counter aggregation were rejected.
The retained combat result is 87.149 ms, down from 99.473 ms; all image and
runtime gates passed. The design is in
`~/.cache/plans/2026-08-20-four-wide-world-kernel-design.md`.

## Completed Segment 29: exact flex setup and strip batching

Commit `31956c54` records the retained full-resolution baseline: 99.473 ms frame,
60.864 ms world, 24.645 ms entities, 19.726 ms flex entities, and 17.863 ms
inside the flex triangle loop. Segment 29 found substantial logical strip/fan
reuse, but no tested exact batching representation reduced end-to-end cost.

### Results

Across 144 frames, 62,754 command groups encode 161,205 source triangles with
286,713 command vertices instead of 483,615 flattened corner references. That
is 40.72% command-corner reuse. Meshes contain only 99,580 unique projected
vertices, 79.41% fewer than flattened corner references. After bbox and winding
rejection, the live set still contains 218,214 corner references but only
142,245 unique command occurrences, preserving 34.81% potential reuse.

The reuse ratios did not predict Pentium-MMX cost:

- Mesh-batched projection changed frame 99.473 -> 99.443 ms and flex triangles
  17.863 -> 17.833 ms. The 30 us change is within noise and did not justify
  eager loops plus a second access path.
- A lazy per-entity command-ID cache of opaque-affine corners regressed frame to
  99.621 ms and flex triangles to 18.043 ms.
- A group-local rolling strip/fan corner cache regressed frame to 99.699 ms and
  flex triangles to 18.087 ms.

All prototypes preserved the image gates, but cache checks, pointer indirection,
validity state, changed calling shape, and cache footprint cost more than the
few scalar assignments and multiplies removed. The declared two-failed-cache
stop condition was reached. No renderer mechanism was retained; the final
reproduction returned exactly to 99.473 ms frame, 60.864 ms world, 24.645 ms
entities, and 17.863 ms flex triangles with all checks passing. Future flex work
must replace more of scan conversion or triangle setup, not cache command
records around the current rasterizer.

## Segment 20: retail player frame-order correctness

Commit `a53e866e` made the retail Corvus visible and replaced the incompatible
185-frame watcher model with the 1,433-frame `models/player/elf/tris.fm` asset.
Interactive testing then proved that frame count alone was insufficient: game
code emits the 1,423 logical indices in `m_player.h`, while the retail FM stores
the same normal animations in another order. Logical frame 1 is `180turn1`,
but retail physical frame 1 is `4swim1`; `180turn1` is physical frame 908.

### Objective and frozen workload

Build and validate a retail-asset adapter that maps logical player frame names
to physical FM frame indices. Apply it consistently to current, old, swap,
skeleton-placement, and reference-placement indexing. The workload remains the
corrected-Corvus combat sweep, but its player pixels intentionally change to
the semantically correct animation. This starts a new non-comparable segment.

### Metric contract

- **Primary correctness metric**: all automated capture gates pass with Corvus
  using name-mapped retail frames; performance telemetry remains observational
  until the corrected capture becomes the new baseline.
- **Hard constraints**: no frozen-pose workaround, animation-state exception,
  game protocol change, workload shortcut, temporal shortcut, or PAK mutation;
  unsupported retail animations must fall back visibly and deterministically
  instead of indexing an unrelated pose.
- **Secondary guardrails**: P55C-compatible build, no missing player model,
  current/old/swap/skeleton/reference indices all share one mapping, generated
  frame-name data matches `m_player.h`, and entity/frame timings do not show an
  unexplained regression.
- **Interactive acceptance**: after automated gates, test idle, running,
  turning, weapon use, damage, and death in DOSBox Staging. Do not call player
  animation correct until this manual sequence passes.

The ruler separates the bug directly: only 1 of the first 1,423 logical indices
already names the same physical frame, while 1,351 names can be matched exactly
elsewhere in the retail model. The old direct indexing therefore cannot be
semantically correct even though a single screenshot is non-T-posed.

### Stop conditions

Stop after a clean automated baseline plus interactive animation acceptance,
on a reproducible model-format incompatibility, or on user interruption. Do
not resume representation optimization until Corvus animation correctness is
established.

## Segment 18: 2x entity architecture without mesh LOD

Source baseline is commit `47004d9e`: retained world material patching, inline
skin sampling, and default 5x5 microtriangle masks. The frozen combat frame is
114.988 ms, with entities 28.232 ms, flex 19.783 ms, and brush entities 5.092
ms.

### Objective and Frozen Workload

Reduce the complete entity surface to `entities_us <= 14,116` (2x versus the
Segment-18 source) without real mesh LOD. Attack the measured setup-dominated
architecture in this order: (1) a complete default affine opaque-flex polyset
path, (2) an exact z-tested brush span assembly sibling, (3) early visible
triangle command streams, and (4) remaining sprite/entity classes if needed.
The workload remains the frozen Segment-16/17 tutorial2 combat sweep: planted
gorgon + rat_giant, `angermonsters`, stationary player, deterministic effects,
and a fresh 7.5-degree camera orbit every measured frame.

### Metric Contract

- **Primary**: `entities_us` (microseconds/frame, lower is better).
- **Secondary decision metrics**: `frame_us`, `ent_flex_us`, `flex_tris_us`,
  `ent_brush_us`, `ent_sprite_us`, flex triangle/span/block/pixel counters, all
  other existing pools, and P55C static telemetry.
- **Hard functional guards**: combat `status=PASS`; P55C/Pentium-MMX-compatible
  instructions only; no gameplay, workload, resolution, temporal, benchmark,
  model-count, or cadence shortcuts; clipped/translucent/debug/unusual exact
  fallbacks remain.
- **Unaffected-output guard**: EFFECTS remains under its historical 0.06% of
  pixels over 2 LSB; RENDER and non-flex UI/world captures remain exact unless
  their differences are solely caused by accepted flex-model pixels.
- **Flex quality guards**: FLEXOLD/FLEXMID/FLEXNEW/FLEXSKEL/COMBAT each remain
  at or below 2.0% whole-frame pixels over 2 LSB and at or above 32 dB RGB
  PSNR versus exact Segment-16 captures. Inspect accepted paths for silhouette
  holes, depth leaks, texture boiling, and objectionable lighting banding.
- Accepted quality paths are default-on. Exact fallbacks may remain for near
  clipping, translucency, unusual materials, and diagnosis.
- Real mesh LOD is explicitly out of scope for this segment.

The ruler separates realistic cases: the same frozen workload reports 28.232
ms entities with normal winding culling, while disabling that production cull
previously raised entities by about 14.3 ms. The current 18.990 ms flex
triangle pool processes only about 5,765 attempted pixels/frame through 1,937
spans and 1,473 blocks, proving setup rather than fill is the target. Harness,
workload, captures, and quality limits freeze after the new baseline; the
additional emitted metrics expose already-existing counters only.

### Stop Conditions

Stop at `entities_us <= 14,116`, after the listed exact/affine mechanisms and
two genuinely lower-work representations are measured, after three consecutive
discarded distinct representation-level mechanisms, on user interruption, or
at a tooling/measurement dead end. Following the user's explicit pivot, stop
building local sprite/span variants: the remaining flex path must process an
order of magnitude fewer raster primitives. Real mesh LOD remains out of scope;
surfel and 2.5D impostor representations are in scope.

## Segment 17: stable-key generated/patched kernels

Source baseline is commit `4b677d7b`: default cached 5x5 flex masks plus the
retained world and BlendRect wins. The frozen combat frame is 115.971 ms, with
world 70.245 ms and entities 28.471 ms.

### Objective and Frozen Workload

Implement and measure, in order, (1) a world paint kernel specialized for
stable material constants, then (2) a whole-flex kernel specialized for stable
skin constants. The workload remains the Segment-16 tutorial2 combat sweep:
planted gorgon + rat_giant, `angermonsters`, stationary player, deterministic
effects, and a fresh 7.5-degree camera orbit every measured frame.

### Metric Contract

- **Primary**: `frame_us` (microseconds/frame, lower is better).
- **Secondary decision metrics**: `world_us` for the material kernel,
  `entities_us` and flex telemetry for the skin kernel, plus all existing pool
  and P55C static metrics.
- **Hard functional guards**: combat `status=PASS`; P55C/Pentium-MMX-compatible
  instructions only; no gameplay, workload, resolution, temporal, or benchmark
  shortcuts; exact/debug and clipped/translucent/unusual fallbacks remain.
- **Output guards**: preserve the Segment-16 EFFECTS exact budget and its
  RENDER/FLEXOLD/FLEXMID/FLEXNEW/FLEXSKEL/COMBAT quality limits. World material
  specialization must be pixel/depth exact. Flex specialization may retain the
  already accepted default 5x5 mask behavior but may not widen its quality
  budget.
- **Code generation guard**: patch only stable material/skin addresses and
  dimensions, never per-span interpolation, framebuffer positions, light-cell
  rows, or workload-derived values. Generated or patched code must use a fixed
  documented ABI and deterministic patch-site table.

The ruler separates realistic cases: the retained world assembly previously
moved world 92.0 -> 70.2 ms, while the flex path remains about 20 ms of the
28.5 ms entity pool. The Segment-16 census proves amortization (2,630 world
pixels/material key and 238 flex source triangles/skin key). The PMCA baseline
is rebased to `4b677d7b` because the retained alternate flex path changed an old
snippet that does not model its eliminated work. Harness, workload, captures,
metrics, and gates freeze after the new baseline.

### Stop Conditions

Run the world material mechanism through full DOSBox and quality checks before
starting flex. Then run the whole-flex per-skin mechanism. Stop after both are
kept or rejected, after two implementation-level failures of one mechanism,
on user interruption, or at a tooling/measurement dead end.

## Segment 16: default-quality entity architecture

Source baseline is commit `9fcb0901`: exact flex rasterization plus the retained
world and BlendRect wins. The user authorized deliberate flex-model pixel
changes when they do not look bad, and requires an accepted fast path to be
enabled by default rather than opt-in. World, effects, UI, gameplay, and model
semantics remain unchanged.

### Objective and Frozen Workload

Reduce the frozen combat workload's complete entity pool from about 28.8 ms to
14.4 ms (2x), with 9.6 ms as the 3x stretch target. The workload remains
tutorial2 with planted gorgon + rat_giant, `angermonsters`, stationary player,
7.5-degree camera orbit, and deterministic renderer-boundary effects.

### Metric Contract

- **Primary**: `entities_us` (microseconds/frame, lower is better).
- **Secondary**: `frame_us`, `flex_prologue_us`, flex triangle/span/block/pixel
  counters, world/blend/particles pools, and P55C static telemetry.
- **Hard functional guards**: combat `status=PASS`; P55C/Pentium-MMX-compatible
  instructions; no gameplay, workload, resolution, temporal, or benchmark
  shortcuts; exact C fallback retained for clipped/translucent/unusual paths.
- **Unaffected-output guard**: EFFECTS.PPM stays under the historical 0.06% of
  pixels over 2 LSB.
- **Flex quality guards**: RENDER, FLEXOLD, FLEXMID, FLEXNEW, FLEXSKEL, and the
  frozen combat capture each stay at or below 2.0% whole-frame pixels over
  2 LSB and at or above 32 dB RGB PSNR versus exact Segment-16 captures.
  Accepted changes must also pass direct visual inspection for silhouette
  holes, depth leaks, texture swimming/boiling, and objectionable lighting
  banding. These numerical limits are rejection backstops, not substitutes for
  visual inspection.
- An accepted renderer is default-on. An environment/cvar escape hatch may
  preserve the exact path for diagnosis, but is not the shipping default.

The ruler separates realistic cases: the exact source reports about 28.8 ms
entities / 20.4 ms flex, while the earlier RGB-affine flex experiment moved the
entity metric by 12.1 ms and visibly changed 210 gate pixels. The six-image
quality suite records that contrast while covering frame interpolation,
skeletal deformation, general rendering, and the actual combat view. Harness,
workload, captures, metrics, and quality limits freeze after the baseline.

### Segment-16 Scope and Stop Conditions

First census visible triangle max-edge and bounding-box classes, then compare
two distinct tiny-triangle architectures: Quake-style recursive subdivision
and precomputed microtriangle coverage masks. Stop after both are measured and
visually compared, at `entities_us <= 14,400`, after both mechanisms fail the
quality/performance contract, on user interruption, or at a tooling dead end.

## Segment 15: total-frame big swings

Source baseline is commit `4ad7a131`: validated exact temporal mapping plus the
fixed-ABI scalar PMMX world paint kernel. The kernel reduced combat world time
92.0 -> 71.8 ms and total frame time 166.3 -> 146.5 ms with all gates passing.

## Objective and Workload
Reach a 2x speedup over the validated post-temporal 166.3 ms combat frame while
preserving exact renderer output. The frozen workload is tutorial2 with planted
gorgon + rat_giant, `angermonsters`, stationary player, 7.5-degree camera orbit,
and deterministic renderer-boundary effects. Temporal reuse is inactive because
the orbit exceeds its 3-degree scheduler gate; every measured frame is fresh.

## Metric Contract
- **Primary**: `frame_us` (microseconds/frame, lower is better) from the frozen
  deterministic combat workload.
- **Hard correctness guardrails**: combat `status=PASS`; RENDER.PPM and
  EFFECTS.PPM satisfy the existing <=0.06% pixels-over-2-LSB gates.
- **Architecture guardrail**: P55C/Pentium-MMX-compatible instructions only;
  no Pentium-II ISA, UB, benchmark detection, or workload/gate changes.
- **Secondary guardrails**: no unexplained regression in world/entity pools or
  in `pmca_world_cycles`; exact C fallbacks remain for debug/unusual paths.
- **Secondary telemetry**: world/entities/blend/particles/lights/present/clear,
  pm-mca manifest CPIs, weighted world cycles, and pixel/work counters.

Ruler sensitivity is established by the source pools: blend specialization
previously measured 40.5 -> 9.2 ms on this exact workload class, and the new
world assembly kernel measured 92.0 -> 71.8 ms. Harness, workload, metrics, and
pixel gates freeze after the baseline.

## How to Run
`./autoresearch.sh` builds SILVER.EXE, prices PMMX loops and the world path,
then runs the frozen combat workload. `autoresearch.checks.sh` regenerates and
gates renderer proofs after each passing run.

## Files in Scope
- `dos/ref_soft/ref_soft_raster.c` — world/flex kernels and dispatch
- `dos/ref_soft/ref_soft_framebuffer.c` — exact blend/present kernels
- renderer-local headers for fixed ABI/telemetry only
- `scripts/pm_mca*.py`, manifest — static P55C telemetry only
- autoresearch contract, harness, checks, and ideas files

## Off Limits
Gameplay, BSP/model-loading semantics, networking, sound, PAKs, vendor data,
toolchains, workload/camera changes, gate loosening, resolution/format changes,
and temporal-cadence shortcuts.

## Hard Constraints
C99/DJGPP `-Wall -Werror`; P55C-compatible instructions; exact RGB565/depth/
coverage semantics on gated workloads; no races, UB, self-modifying-code
requirement, or benchmark-specific shortcuts.

## Stop Conditions
Stop at `frame_us <= 83,150` (2x vs the 166.3 ms validated source), after 3
consecutive discarded big-swing mechanisms with no distinct architecture left,
on user interruption, or at a tooling/measurement dead end.
