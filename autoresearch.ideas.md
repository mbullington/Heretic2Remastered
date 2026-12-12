# Playable DOS renderer: untried mechanisms

Re-ranked after the fused-block-kernel keep (`41311fb`, suite 276,845) and the
H2DOS_SW_DIAGPATHS per-path census (DIAG runs, reverted after measurement).
**Fresh world ground truth (per frame):** sstown walked 96.2k px — **100%
through the fused kernel** (95.7k fused px, 3,479 blocks; C mixed loop 0
iters, 16-bit run 0 px, alpha loop 0 px, zrun 134); hive1 84.1k fused px +
5.4k zrun; tutorial2 80.2k fused + 2.0k zrun. World all-in = 62-68
inst/walked-px (replica kernel all-in ~40) => **machinery ~22-28 inst/px ~=
40% of world** (~26ms sstown, ~65ms suite): block preambles (~150-250 inst x
3.5k blocks), row scan/edge loops (3.1k rows), face gradient/light setup (484
faces), BSP/transform residue. Entities sstown: flex-tris bucket 20.6ms =
625 tris x ~3,730 inst (setup-dominated; only ~7.7k px painted) + dynamic
4.6ms. Lights 6.5 / blend 4.8 / particles 3.4 / sky 1.5 / clear 1.0.
**Killed by measurement:** the C mixed-coverage loop and 16-bit run lanes are
ZERO on all three maps post-fused-kernel — do not build packed lanes for them
(old idea #2 dead). **Playability math (frozen ruler, 100.57 cyc/us):** 33.3ms
= 3.35M cycles/frame. Architecture floor ~= kernel 10 inst/px x 80k px (8ms)
+ machinery floor (~9ms) + entities floor (~7ms) + fx floor (~6ms) + misc
(3ms) ~= 33ms — 30 FPS sits AT the floor: it requires the full diet campaign
below AND at least one structural cut (flex representation). The 10x suite
target (~9.5ms/map) is below this architecture's floor under the frozen
contract; treat playable as the real goal.

**Ruler anomaly measured (BCOST-STR6.TXT, benchstr.c):** DOSBox 0.82.2
dynrec charges string ops per INSTRUCTION, not per element: `rep
movsw/movsd/stosw` cost ~0.004 cycles/word (1280 words for ~5 cycles) —
~1000x undercharged vs the 1.0 cyc/inst model (reconfirmed: 5-inst loop =
5.000 cyc/elem; MMX movq copy = 1.5/word = exactly its inst count). Bulk
copies/fills/scans are FREE. **But the world kernel cannot use it (step
census, DIAGSTEPS, 100 frames/map):** only 0.04% of painted px have texel
steps < 1/4 px, 1.1% < 1/px, and ikey_step==0 (constant-z block) is 0.7% —
these maps are close, angled, texture-dense; constant-texel/constant-z
stretches for rep-stosw/stosd batching are absent. String ops apply to
clear/present/pure row copies (~4ms suite) and possibly blend/sky internals.
Per-px texturing at >=1 texel/px for ~99% of px is irreducible under the
frozen resolution/quality gates: world core floor ~= 12 inst/px (unrolled,
no-wrap) ~= 9-11ms/map. **Endpoint math after all mechanisms below:** sstown
~35ms (world ~20: core 12/px + kernel amortized ~3/px + machinery ~6 after
per-face fusion; entities ~8 with impostors; fx ~7 dieted; misc ~1.5),
hive1/tutorial2 ~30-31 (no sstown-style lights pool) — the 33.3ms playable
milestone is reachable but tight on sstown; the literal 10x (~9.5ms/map) is
below the architecture floor under the frozen contract and is NOT reachable
by mechanisms (only by contract levers: resolution, quality budgets, or
temporal reuse — all currently frozen).

**Older calibration facts still valid (BCOST-d5):** ~1.0 emulated cycle per
executed instruction (ALU/mem/imul/idiv/FPU/MMX all equal); no cache
modeling; SMC patch ~12 cycles; uclock ~400 cycles. Ruler is pure instruction
count — hoisting operands to registers saves NOTHING; only fewer instructions
count. **Latent finding:** binary layout shift changes ~182-460 px on
sstown/tutorial2 (within gates; suspect sw_clut_select collisions). CLUT-key
fix is a correctness experiment, orthogonal to speed.

1. **DONE (kept, `41311fb`): fused per-block m8 kernel replaced the per-run
   dispatch** — one asm call per 128px block walks the covermask, batch-steps
   gradients, resolves light per run; 17-inst/px GPR core. sstown world
   68.9→65.3ms; suite 280,112→276,845. Residual headroom in the same kernel:
   the px core re-reads iu_step/it_step/ikey_step from ctx memory every px
   (`add r,[ctx+K]`), ~3 of 17 inst; hoisting them into the 48-byte stack
   frame at kernel entry saves ~6% of core time. The stack park slot
   ([esp+44]) costs a store+load per px; a reg juggle (e.g., derive u into
   ebp-free window) is unlikely to beat it. Only revisit with replica
   timing evidence.
2. **World kernel core diet: no-wrap run specialization + x2 unroll.**
   (No-wrap confirmed common across runs by the step census: steps are
   >= 1/px but runs are ~7px, so u/t rarely cross a texture boundary
   mid-run — verify with a wrap counter in the replica.) NOTE: texel_k is NOT linear in k (floor from >>16
   break linearity — Bresenham carries), so per-px iu/it stepping and the two
   sar extractions must stay. The win is elsewhere: when a run's u/t windows
   provably do not wrap (check once per run: (iu>>16) and (iu + L*step)>>16
   both inside [0,width), same for t), the two AND masks drop; x2 unroll
   amortizes dec/jnz and
   fb/zb pointer advances. 17 -> ~11-12 inst/px on straight runs (the
   majority); general loop stays the wrapping fallback. Exact output;
   replica-first (extend benchblk cases with wrap/no-wrap mixes). Expect
   kernel -25-30% ~= -8-10ms sstown.
3. **Flex triangle setup diet (~19% of sstown frame, 60.4ms suite).** 625
   tris x 3,730 inst = 20.6ms for ~7.7k painted px. The per-tri loop body in
   SW_RasterFlexEntity is C x87 bloat: corner-struct fills, per-tri float
   chains. Rework as tight asm/int sequences preserving float op order, hoist
   per-entity invariants out of the per-tri loop, trim per-corner struct
   writes. Target ~1,500 inst/tri → -8-10ms sstown. Prefer bit-exact (same
   op order); validate FLEX/COMBAT captures before/after.
4. **World machinery: PER-FACE FUSION (structural, not a diet).** Extend
   the fused-kernel pattern one level up: one asm call per FACE that
   internally runs the row scan (edge walk, xa/xb), per-row start values,
   block preambles (2 fdiv + steps — fdiv is 1 cycle, the bloat is x87
   codegen), and the paint kernel — eliminating the C per-row/per-block
   machinery entirely (~150-250 inst/block + ~100-150/row + dispatch).
   Machinery 26ms sstown -> ~6-8ms. Delicate: reproduce float op order
   bit-for-bit in asm (row xa/xb edge interpolation feeds visible texel
   placement) — build in stages (rows first, then preamble), validating
   PPM-exactness at each stage. This is the "fundamentally less work"
   version of the machinery diet: delete layers, don't trim them.
5. **FX loop diets:** lights 6.5ms (sstown), blend 4.8ms, particles 3.4ms —
   same instruction-count medicine; -5-6ms sstown total.
6. **Flex representation change (structural, contract scope):** surfel or
   2.5D impostor shells for distant/small monsters — the only identified
   lever that cuts WORK, not just instructions, in the entity pool. Offline
   falsifier first (captured cameras through a candidate, FLEX gates).
   Sequence after the setup diet lands.
7. **Kernel per-run/word overhead trim** (light endpoint check ~12 inst/run,
   word walk) and a zrun lane for hive1 (5.4k px) — fold into later passes.
8. **Held/low:** tile binning (covermask caps culling); CLUT collision fix
   (correctness); prelit surface cache (shade rows already LUT-minimal);
   forward texturing; error-budget shading (banding risk).

Rejected with reasons (do not re-propose without new evidence): constant-z
specialization (bet 4) — per-block subdivision with exact endpoints already
amortizes perspective to ~0/px; AET shared-edge fill (bet 5) — third loss in
the setup-amortization family per segments 29/31; sorted spans (bet 6) —
covermask measured low overdraw; PVS (bet 10) — already implemented; swizzled
textures (bet 12) — calibration proves no cache modeling, rejected; 8-bit
colormap pipeline (bet 14) — already the design (src8 palettes, shade rows,
flex CLUT); deferred lighting (bet 15) — sstown lights already cut 12.2->6.5ms
and world shading is LUT-based; temporal reprojection (bet 16) — contract
excludes temporal shortcuts, Watkins measured ~0.1% gain; VQ codebooks (bet 19)
— negative prior; column DDA world rewrite (bet 20) — last-resort only;
Bresenham error-term stepping (bet 8) — worthwhile only where it removes
instructions, fold into idea 1/3 diet audits rather than its own experiment;
foveated/error-budget shading (bet 9) — held, banding-inspection risk;
x87-as-second-ALU (bet 17) — calibration voids the overlap argument, FPU ops
are just cheap instructions, fold into idea 3.

Tooling notes for offline falsifiers: guest exe names must be 8.3
(BENCHCOST.EXE not BCOST.EXE); DJGPP fopen silently truncates long names in
this config (write results as short names); host env vars do NOT reach the
guest — use H2DOS_BENCH_EXTRA_SET pipeline env or argv; 36MB BSS loads fine.
**Replica-harithness lesson (BLK5–BLK9):** a diff_suite tuple bug
(b_asm=0) made every "fusedasm" pairing silently compare the C model against
itself — 20k cases of false bit-exactness while the real asm froze texels
from px1 (in-place `sar` without reloading the full fixed-point coordinate;
the old 4-wide kernel was safe only because it re-spilled from MMX every px).
Rules going forward: (a) every asm-under-test must be reached by an explicit
probe case whose expected output is hand-computable; (b) audit which impl
code a diff tuple actually dispatches before trusting bad=0; (c) a crashed
guest truncates its output file mid-stream — treat short artifact files as
failures, not passes. benchblk.c now carries a `stage=probe` deterministic
case (expected texel sequence printed) plus corrected diff args; keep that
pattern for future kernel replicas.
