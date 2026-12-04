# Fused, tiled Canny edge detection on a Xeon CPU

18-645 How to Write Fast Code, Team 11: Pranav Kumara, Aman Gupta, Krish Patel.

A Canny edge detector for 8-bit grayscale images. Gaussian blur, Sobel, non-maximum suppression (NMS) and the double threshold run together on small tiles with AVX2 integer kernels, so the intermediate images stay in the L1/L2 caches. OpenMP spreads the tiles over the cores. Hysteresis then tracks the edges in horizontal slabs and joins paths that cross slab borders.

Every frame the program times is checked byte for byte against a plain scalar implementation of the same algorithm.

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
| `src/kernels/gaussian/` | 5x5 Gaussian as two 5-tap passes (horizontal with shifted loads, vertical over a 5-row ring), Q15 `vpmulhrsw` |
| `src/kernels/sobel/` | 3x3 Sobel, 10 rows x 32 columns per iteration, values kept in registers while sliding down |
| `src/kernels/nms/` | NMS + double threshold in one pass: direction by compares, one threshold per direction, 3 blends |
| `src/kernels/hysteresis/` | Edge tracking on 1-bit-per-pixel masks (AVX2 pack/unpack), sweeps + queue, seam collection |
| `src/reference/canny_reference.hpp` | Scalar baseline with the same integer math (the correctness oracle) |
| `src/drivers/canny_frame.cpp` | Frame benchmark + correctness check |
| `src/drivers/l1_*.cpp` | Kernel benchmarks on L1-resident data (cycles from the core-cycle counter) |
| `scripts/` | Input generation, the measurement sweep, and the plots |
| `results/` | The measured CSV files used in the report |
| `report/` | The final report (PDF and LaTeX source) |
| `archive/` | Earlier versions and experiments, kept for reference. None of it is built. It is in the git repository (branch `final`) but not in the submission zip |

## Settings

These are fixed, matching the report:

- **Gaussian:** sigma = 1.
- **Thresholds:** low = 60, high = 120 on M = |Gx| + |Gy|.
- **Tiles:** 64 x 320 label pixels.
