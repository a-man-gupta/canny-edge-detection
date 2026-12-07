# Fused, tiled Canny edge detection on a Xeon CPU

18-645 How to Write Fast Code, Team 11: Pranav Kumara, Aman Gupta, Krish Patel.

A Canny edge detector for 8-bit grayscale images. Gaussian blur, Sobel, non-maximum suppression (NMS) and the double threshold run together on small tiles with AVX2 integer kernels, so the intermediate images stay in the L1/L2 caches. OpenMP spreads the tiles over the cores. Hysteresis then tracks the edges in horizontal slabs and joins paths that cross slab borders.

Every frame the program times is checked byte for byte against a plain scalar implementation of the same algorithm.

## Gaussian results on the production tile

Each interior tile produces 320 × 64 label pixels. The first pass produces 12 blurred rows. Each of the next seven passes reuses four blurred rows and produces eight new ones. Sobel consumes 354 columns per row. The weighted kernel uses aligned scratch bands and carries four rows of horizontal results between passes.

| Kernel | New blur rows | Cycles per valid pixel | Operations per core cycle | Percent of kernel peak |
|---|---:|---:|---:|---:|
| Weighted Q15 (production) | 12 | 0.615 | 22.75 | 47.4% |
| Weighted Q15 (production) | 8 | 0.616 | 22.74 | 47.4% |
| Byte-average binomial (experiment) | 12 | 0.355 | 45.89 | 71.7% |
| Byte-average binomial (experiment) | 8 | 0.389 | 46.01 | 71.9% |

These warm-kernel measurements use ECE024 core 8. Each entry is the median of three rounds, with nine trials of 60,000 calls per round. Cycles per valid pixel compares the same 354 useful columns. The Q15 rate counts 14 useful integer operations per valid pixel against a peak of 48 per cycle. The AVG rate counts executed byte averages, including setup and padded lanes, against a peak of 64 per cycle. AVG uses different weights and rounding. Both benchmarks check their own scalar reference. The project correctness suite also checked production labels and edges on 25 frames, including the 4K photo. [Per-round results](results/gaussian-tile-passes.csv)

To reproduce on ECE024:

```bash
make build/l1_gaussian.x build/l1_gaussian_avg_8.x build/l1_gaussian_avg_12.x
for rows in 12 8; do
  taskset -c 8 build/l1_gaussian.x 60000 9 "$rows"
  taskset -c 8 "build/l1_gaussian_avg_${rows}.x" 60000 9 avg
done
```

The report and its original sweep CSVs describe the earlier kernel revision. The table above covers the current Gaussian implementation.

## Machine

Built and measured on **ece024.ece.local.cmu.edu**:

- **CPU:** 2 x Intel Xeon Silver 4208 (Cascade Lake), 8 cores per socket, 2.1 GHz base.
- **Cache:** 32 KB L1D and 1 MB L2 per core.
- **Software:** GCC 8.5, OpenMP.

Every kernel uses AVX2 only (no AVX-512).

## Build and run

```bash
make            # builds everything into build/
make check      # pipeline == scalar baseline on many sizes and patterns, plus the kernel checks
make frame      # one 4K photo: baseline time, pipeline time, speedup (THREADS=16)
make l1         # each kernel on L1-resident data, pinned to one core (CORE=10)
make sweep      # all measurements in the report -> results/*.csv (5 repeats, about 10 minutes)
make asm        # kernel disassembly -> build/*.S
```

The sweep needs the extra image sizes. Generate them once from the 4K Earth photo (`inputs/earth-3840x2160.raw`, an Apollo image of the Earth) (needs numpy and Pillow, both installed on ece024):

```bash
python3 scripts/make_inputs.py
```

Run any size directly:

```bash
OMP_PLACES=cores OMP_PROC_BIND=close ./build/canny_frame.x 3840 2160 16 21 inputs/earth-3840x2160.raw
```

The arguments are width, height, threads, trials, and either an input file or `noise`, `ramp` or `flat`. An optional last argument writes the edge map, as raw 0/255 bytes, to that file.

The program prints `RESULT ... baseline_ms=.. total_ms=.. speedup=.. exact`. It stops with `FAIL` if any label or edge differs from the baseline.

## Code map

| File | What it does |
|---|---|
| `src/pipeline/canny_tiled.{hpp,cpp}` | The whole pipeline: tiles, the 12 → 10 → 8 row passes, per-worker buffers, OpenMP phases, slab seams |
| `src/kernels/gaussian/` | 5x5 Gaussian as two 5-tap passes (horizontal with shifted loads, vertical with four rows of history), Q15 `vpmulhrsw` |
| `src/kernels/sobel/` | 3x3 Sobel, 10 rows x 32 columns per iteration, values kept in registers while sliding down |
| `src/kernels/nms/` | NMS + double threshold in one pass: direction by compares, one threshold per direction, 3 blends |
| `src/kernels/hysteresis/` | Edge tracking on 1-bit-per-pixel masks (AVX2 pack/unpack), sweeps + queue, seam collection |
| `src/reference/canny_reference.hpp` | Scalar baseline with the same integer math (the correctness oracle) |
| `src/drivers/canny_frame.cpp` | Frame benchmark + correctness check |
| `src/drivers/l1_*.cpp` | Kernel benchmarks on L1-resident data (cycles from the core-cycle counter) |
| `scripts/` | Input generation, the measurement sweep, and the plots |
| `results/` | Report measurements and the subsequent Gaussian tile-pass measurements |
| `report/` | The final report (PDF and LaTeX source) |
| `archive/` | Earlier versions and experiments. The optional AVG benchmark builds the archived byte-average filter. It is in the git repository (branch `final`) but not in the submission zip |

## Settings

These are fixed, matching the report:

- **Gaussian:** sigma = 1.
- **Thresholds:** low = 60, high = 120 on M = |Gx| + |Gy|.
- **Tiles:** 64 x 320 label pixels.
