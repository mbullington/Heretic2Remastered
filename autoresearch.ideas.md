# Playable DOS renderer: untried mechanisms

Re-ranked after cost-model calibration and world decomposition (segment 36,
post-experiment-2). **Calibration facts (BCOST-d5.TXT, 100.57 cyc/uclock-tick):**
DOSBox dynrec charges ~1.0 emulated cycle per *executed instruction* — ALU,
memory r/w, imul, idiv, fadd/fmul/fdiv, fild/fistp, MMX movq/paddd, emms,
call+ret all equal; **no cache modeling** (stride-4 == stride-512; small-table
== 4MB-table gathers); SMC immediate patching ~12 cycles per retranslated
block (patched kernels are fine); uclock() ~400 cycles/call. The ruler is pure
instruction count; P55C pairing/u-v-pipe folklore is irrelevant; anything
that adds instructions to save cycles pessimal. **World decomposition (sstown
68.9ms, diagnostics passed gates then reverted):** spans path (draw_face_spans)
= 86% of world time, face setup outside spans ~2ms. Per-frame pixel mix:
walked 96.2k px, m8 packed kernel 67.6k (70%), C mixed-coverage loop 16.3k
iters (17%, only ~8.8k painted), zrun 148, cheap-skipped 19.5k; 8,562
shade-row calls, 3,601 blocks, 3,063 spans/rows, 484 faces. Rough split of
world time: m8 kernel path ~38%, C mixed loop ~12%, block preamble ~10-12%,
row/edge math ~5%, run dispatch/merge ~6%, faces ~3-6%, ~15-20% residue.
hive1: m8 = 80% of walked; tutorial2: m8 = 88%. Replica-measured kernels:
m8_packed ~24.7 cyc/px marginal (~17 static inst/px + group/check/amortized
setup), 16-bit run ~54 cyc/px, zrun ~61. ~108 cycles per accepted world pixel
total — kernel diet and machinery diet both have room. **Latent finding:** any
binary layout shift deterministically changes ~182–460 px on sstown/tutorial2
(within gates; suspect sw_clut_select collisions — low-entropy light key XOR
skin heap pointer). A CLUT-key fix is a correctness experiment, orthogonal to
speed; it will legitimately change output pixels, so gate against captures
and treat diffs carefully.

1. **m8 packed-kernel instruction diet (highest certainty, biggest pool).**
   The m8 path is ~38% of world and walks 67–79k px/frame/map. Static core is
   ~17 inst/px; measured all-in 24.7. Design targets ~13–14 inst/px: hoist one
   iu/it GPR extraction per 4-px group (then plain adds within the group
   instead of MMX round trips every px), unrolled fb/zb pointer increments,
   optionally paired word stores; shave the per-group light-cell check; keep
   the ctx ABI and patch sites (segment-17 discipline), exact output. Expect
   ~25–35% off the m8 pool ≈ 6–9ms per map. De-risk offline first: extend the
   benchcost replica to run old+new kernels over identical inputs, diff fb/zb
   bit-exact, and measure cyc/px before touching the renderer.
2. **C mixed-coverage loop -> masked packed kernel (~12% pool on sstown,
   ~6.5–7% on hive1/tutorial2).** 16.3k iterations/frame on sstown walk the
   same per-pixel address math in scalar C (only ~8.8k paint). A packed
   kernel with a pixel mask (covermask bits already computed) or simple
   covered-run split reuses the m8 machinery. Note the failed subtraction
   probe (skipping C-loop shading via env rose frame time 21ms — z/coverage
   side effects broke the measurement); the real pool is loop machinery, not
   shading. Exact output.
3. **Block-preamble + span-machinery diet (setup pools, instr-count not
   cycles).** FPU ops are 1 cycle, but C's x87 codegen pays fld/fstp stack
   ping-pong per expression (~2-3x the op count). Per-block preamble
   (~150-250 inst x 3,601 blocks), row scan conversion (3,063 rows), face
   gradient setup (484), run-merge scan. Tight asm or int-math rewrites keep
   identical IEEE results where output-visible (or bit-exact integer forms);
   target the ~10-12% block pool + ~5% rows + ~6% dispatch. Same medicine
   later for flex triangle setup (~3,900 cyc/tri, 26% suite pool in
   entities) and light/blend/particle loops.
4. **Entity representation with measured coverage (scout bet 13 family).**
   Unchanged: offline falsifier first (render one monster from captured
   cameras through a candidate approximation, run FLEX gates before engine
   work). sstown flex ~3,900 cyc/tri setup-dominated; idea 3's setup diet may
   be the cheaper first strike at the same pool.
5. **World-plus-entity opaque tile binning (scout bet 11).** Held; unchanged.
6. **Held, low priority:** per-texel prelit surface cache (bet 1) — shade rows
   already removed most per-pixel shading; forward texturing (bet 7);
   error-budget shading (bet 9) — banding inspection risk; CLUT collision fix
   — correctness, not speed; cheap to try as its own exact-gated experiment.
4. **Entity representation with measured coverage (scout bet 13 family).**
   The entity pool is ~75ms suite-wide and setup-dominated; segment 29/31
   proved caching *around* the triangle rasterizer loses, so the remaining
   lever is fewer raster primitives (surfel/impostor shells are in the
   contract scope) or cheaper per-triangle setup. Offline falsifier first:
   render one monster from captured cameras through a candidate
   approximation and run the FLEX gates before any engine work.
5. **World-plus-entity opaque tile binning (scout bet 11).** Shared
   conservative tile visibility could cut setup in both pools, but covermask
   data caps pure culling; the win must come from shared tile kernels.
   Expensive to build; hold until ideas 1-3 land or stall.
6. **Held, low priority:** per-texel prelit surface cache (scout bet 1) —
   shade rows already removed most per-pixel shading; a true surface cache
   changes output within gates but leaves address/store/step work intact;
   forward texturing (bet 7); error-budget shading (bet 9) — banding
   inspection risk.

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
