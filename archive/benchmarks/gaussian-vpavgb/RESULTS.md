# vpavgb Gaussian: peak and measurements (ECE024, 2026-11-29, uncommitted)

Kernel: `src/kernels/gaussian/gaussian_avg.cpp`. 5x5 binomial [1 4 6 4 1]/16 built only from `vpavgb`
(`t3(l,c,r) = avg(avg(l,r),c)`, applied twice per direction), one Sobel-style main loop: walk down a
32-column group, keep two horizontal rows and two vertical 3-tap rows in registers, slide one row per output.
Now the default Gaussian of the fused pipeline (`canny_fast.x`); `canny_q15.x` builds the old Q15 ring for A/B.
Correctness: bit-exact against `gaussian_avg_ref` + scalar Sobel/NMS/hysteresis in `driver_tiled`
(row, morton, staged; flat/ramp/noise; 5x5 .. 1921x1083) and `make check-tiled` passes.

Machine was shared and busy (load 25-35 on 32 threads, socket 0 saturated). Single-core runs pinned to
cpu9 (hyperthread twin cpu25 idle); 8-thread runs pinned to cpus 1,3,...,15 (socket 1, one thread per core).
16-thread runs were not usable (outliers of 35-120 ms from other users' jobs) and are not reported.

## Peak (analytical) and standalone L1 measurement

One pass of tile work: 12 input rows -> 8 blurred rows, 384 columns (12 groups of 32).
vpavgb executed per pass: 12 x (4 setup rows x 8 + 2 x 2 + 8 rows x 12) = 1,584.

| Bound | Per pass | Peak |
|---|---|---|
| vpavgb ports (p0, p1: 2 per cycle) | 792 cycles | 2 x 32 = **64 executed ops/cycle** |
| Issue width (4 uops/cycle, 3,581 uops counted) | 895 cycles | 1,584 x 32 / 895 = 56.6 ops/cycle |

Measured (`gaussian_avg_bench.x`, core cycles, cpu9, median of 9 trials, 3 runs):
1,140 cycles/pass = **44.5 executed ops/cycle = 69.5% of 64** (79% of the issue bound).
Old Q15 ring, same work: 2,925 cycles/pass. **Speedup 2.55x** (0.40 vs 1.03 cycles per useful pixel).

Port counters per pass (perf, cpu9): uops issued 3,581 (3.14/cycle = 78% of 4); p0 795 + p1 803
(70% busy); p5 307; p4 (stores) 195; p2+p3 (loads) 900. Binding limit: issue width, not the vpavgb ports.

## Fused pipeline (photo inputs, median of 4 alternating rounds, 15 trials each)

| | Filters Q15 -> vpavgb | Total Q15 -> vpavgb | Total change |
|---|---|---|---|
| 1080p, 1 core | 3.60 -> 2.78 ms | 5.94 -> 4.97 ms | -16% |
| 4K, 1 core | 21.88 -> 16.61 ms | 26.54 -> 21.25 ms | -20% |
| 1080p, 8 threads | 0.78 -> 0.60 ms | 1.28 -> 1.07 ms | -16% |
| 4K, 8 threads | 2.86 -> 2.31 ms | 3.95 -> 3.39 ms | -14% |

Gaussian time inside the pipeline (CANNY_STAGE_TIMES, 1 core): 1080p 1.81 -> 1.14 ms (-37%),
4K 7.43 -> 4.31 ms (-42%). The Gaussian was ~50% of filter time with Q15 and is ~40% now.
Absolute times are slower than the handoff numbers because the machine was loaded; compare ratios.

Edge maps vs the old Q15 blur (4K photo): 6% fewer edge pixels, 60% identical, 88-94% within 1 pixel
(no systematic shift: best alignment at offset 0).

## Update: row loop unrolled by four (2026-11-29, evening; machine much quieter)

Change: `gaussian_avg_kernel` writes four output rows per iteration. The window registers rotate roles
(top, mid, new) from step to step, so the slide needs one register copy per four rows instead of four per
row; the output stride is the constant `GAUSS_AVG_OUT_STRIDE` (480 = SOBEL_IN_STRIDE), so the four stores use
fixed offsets. Passes are 8 or 12 rows, so four always divides them.

Assembly (`objdump` of build/gaussian_avg.o): inner loop = 93 instructions for 4 rows (was ~29 per row):
per row 1 row-pointer load + 1 add, 3 loads, 12 vpavgb (2 with a memory operand), vpmovzxbw x2 +
vextracti128, 2 stores; one vmovdqa per 4 rows; no stack traffic (no register spills).
Correctness unchanged: bit-exact in all 45 driver configurations, `make check-tiled`, both photos.

Standalone (cpus 8 and 14, twins idle, 3 alternating pairs): rolled 1,128-1,141 -> unrolled 1,097-1,116
cycles/pass (-2.5%); **46.1 executed ops/cycle = 72.0% of the 64 ops/cycle peak**; 2.63x faster than Q15.

Per pass (perf, cpu8): uops issued 3,581 -> 2,967 (2.71/cycle, 68% of 4); p0 784 + p1 795 (72% busy);
p5 318; loads p2+p3 932; split loads 285 of 720 vector loads (40%); resource stalls 297 cycles (27%);
front-end not delivering 13; branch mispredicts 0; memory stalls 22; 4K aliasing 45.
Remaining limit: cache-line-split loads from the five overlapping unaligned loads (x-2..x+2). Aligned loads
plus vpalignr would remove them but add ~5 port-5 shuffles per row (p5 to ~95%), so they were not used.

Fused pipeline, photo inputs, median of 3 alternating rounds (1 core: cpu8; 8 threads: cpus 0,2,...,14):

| | Filters Q15 -> vpavgb | Total Q15 -> vpavgb | Total change |
|---|---|---|---|
| 1080p, 1 core | 3.00 -> 2.12 ms | 4.79 -> 3.68 ms | -23% |
| 4K, 1 core | 11.41 -> 9.01 ms | 13.60 -> 11.30 ms | -17% |
| 1080p, 8 threads | 0.50 -> 0.39 ms | 0.88 -> 0.69 ms | -22% |
| 4K, 8 threads | 1.81 -> 1.42 ms | 2.45 -> 2.00 ms | -18% |

Gaussian inside the pipeline (CANNY_STAGE_TIMES, 4K, 1 core): 5.74 -> 3.38 ms (-41%); Sobel 2.54 -> 2.48,
NMS 3.22 -> 3.22. 16 threads still not measured (needs a quiet machine).

## Experiment: aligned loads instead of split loads

`src/drivers/gaussian_align_test.cpp`: same kernel, but each row read with two aligned loads and x-1..x+2 built
with vperm2i128 + 4 vpalignr (port 5). Outputs identical. cpus 8 and 14, two rounds each:
unaligned (current) 1,139-1,146 cycles/pass (69% of peak) vs aligned + vpalignr 1,316-1,344 (59-60%):
**16% slower**. Removing the split loads costs 5 port-5 shuffles per row, more than the splits cost. Kept unaligned.
(The pipeline's image rows are also not 32-byte aligned: tile columns start at x - 4 = 320k - 3.)

## Quiet-machine run, new production pipeline (2026-12-03 09:08, load 0.5)

`canny_fast.x` with CANNY_MASK_SEEDS=1 (row mode) runs `canny_avg_tiled` (src/pipeline/canny_tiled.cpp, vpavgb only);
`canny_q15.x` runs the comparison file canny_tiled_old.cpp with the Q15 Gaussian. Both bit-exact against their
references. Photo inputs, 21 trials each, median of 3 alternating rounds. 1 thread: taskset cpu2; 8/16 threads:
OMP_PLACES=cores OMP_PROC_BIND=spread.

| | Filters Q15 -> vpavgb | Total Q15 -> vpavgb | Total change |
|---|---|---|---|
| 1080p, 1 thread | 2.32 -> 1.74 ms | 3.35 -> 2.38 ms | -29% |
| 4K, 1 thread | 9.60 -> 7.67 ms | 12.21 -> 10.36 ms | -15% |
| 1080p, 8 threads | 0.48 -> 0.38 ms | 0.67 -> 0.56 ms | -17% |
| 4K, 8 threads | 1.82 -> 1.43 ms | 2.35 -> 1.97 ms | -16% |
| 1080p, 16 threads | 0.34 -> 0.24 ms | 0.60 -> 0.48 ms | -20% |
| 4K, 16 threads | 1.08 -> 0.81 ms | 1.75 -> 1.49 ms | -15% |

At 4K/16 threads tracking (hysteresis) is 0.69 of 1.49 ms (46%). 1080p/1 thread tracking differs
(1.03 vs 0.64 ms) between the two builds; not yet explained (different edge sets, or the old file's tracking path).
