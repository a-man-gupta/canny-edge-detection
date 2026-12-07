# Team 11 Canny edge detector

CMU 18-645, How to Write Fast Code

Pranav Kumara, Aman Gupta, Krish Patel

This folder contains the byte-average AVX2/OpenMP implementation used for the
final report. It reads an 8-bit grayscale image and produces a binary edge map.
The four kernel directories contain the Gaussian, Sobel, fused NMS and double
threshold, and hysteresis implementations. A small frame driver runs the
pipeline, records timings, and checks the answer against scalar C++.

## Build and check

Build on **ECE024** with GCC 8.5, GNU Make, and OpenMP. ECE024 has two
eight-core Intel Xeon Silver 4208 processors. The submission uses C++17 and
requires an x86-64 CPU with AVX2.

From the repository root on ECE024:

```bash
cd submission
make -j8
make check
```

`make check` tests flat, ramp, and deterministic noise inputs at eight sizes.
The sizes exercise small images, SIMD tails, and partial right and bottom
tiles. With the full repository checkout, the check also runs on the bundled
4K image at `../inputs/earth-3840x2160.raw`. A standalone copy of this folder
can run all 24 synthetic cases. Set `PHOTO=/path/to/earth-3840x2160.raw` to
include the 4K image in that copy.

The driver compares both the intermediate **0/1/2 labels** and the final
**0/255 edge map** against the scalar reference, including the warm-up frame.
A mismatch prints the first pixel that differs and exits with an error.

## Run a frame

To time the 4K image with one or 16 physical cores:

```bash
make frame THREADS=1 TRIALS=21
make frame THREADS=16 TRIALS=21
```

The driver can also generate its own input. This example writes a raw edge map:

```bash
./build/canny_frame.x 640 480 4 3 ramp edges-640x480.raw
```

Arguments are `WIDTH HEIGHT THREADS TRIALS INPUT [EDGES_OUT]`. The input is
`flat`, `ramp`, `noise`, or a raw grayscale file with exactly
`WIDTH × HEIGHT` bytes in row-major order. The minimum width and height are
five pixels. If supplied, the output path receives one byte per pixel,
with 255 for an edge and 0 elsewhere.

Each run prints a `RESULT` line:

- `baseline_ms` is the median of the scalar reference timings.
- `filter_ms` and `track_ms` are the filter and tracking times from the
  trial selected by median whole-frame time.
- `total_ms` is the sum of those two phases. Tracking includes seam rounds.
- `speedup` divides scalar time by the selected whole-frame time.
- `exact` confirms that both labels and final edges matched the reference.

The warm-up and output comparison are outside the reported timings.
`BASELINE_TRIALS` defaults to three. Setting it to zero still computes the
scalar reference for verification and suppresses the scalar timing ratio.

## Read the kernels

| Folder | What to look for |
| --- | --- |
| [Gaussian](src/kernels/gaussian/) | The five-tap blur uses rounded byte averages. A vector averages 32 byte pairs, and the kernel carries partial results down the rows. |
| [Sobel](src/kernels/sobel/) | One loop step computes 10 rows by 32 columns, in two independent groups of 16. The row difference and weighted sum are reused as the window slides. |
| [NMS and threshold](src/kernels/nms/) | The gradient direction selects two neighboring magnitudes. The same loop tests for a local peak, applies both thresholds, and packs a byte label. |
| [Hysteresis](src/kernels/hysteresis/) | Weak and strong labels become bit masks. Tracking extends connections through neighboring pixels, then produces the binary edge map. |

The [tiled pipeline](src/pipeline/canny_tiled.cpp) connects the kernels.
The [scalar reference](src/reference/canny_reference.hpp) uses the same Gaussian
rounding, gradient and threshold rules, and border handling. The
[frame driver](src/drivers/canny_frame.cpp) is the executable entry point.

### One filter tile

The tile owns **64 rows × 320 columns of labels**. Each pass writes eight
label rows.

```text
First pass     16 image rows → 12 blurred rows → 10 gradient rows → 8 label rows
Later passes   4 saved blurred rows + 8 new blurred rows → 10 gradient rows → 8 label rows
```

The filters need neighboring rows above and below the output. Four blurred
rows overlap the next pass, so they stay in the worker's buffer. Sobel writes
three 16-bit planes: horizontal gradient, vertical gradient, and the sum of
their absolute values. NMS consumes those planes and writes rejected, weak,
and strong labels using the report's thresholds of **60 and 120**.

### Parallel schedule

1. **Filter tiles.** OpenMP assigns contiguous runs of row-major tiles. Each
   worker uses private blur and gradient scratch and writes its own label
   rectangle. A barrier makes the full label map available to tracking.
2. **Track slabs.** OpenMP schedules horizontal slabs dynamically. A worker
   that finishes a slab can take another one. This helps when the amount of
   connected weak-edge work varies across the image.
3. **Join slab boundaries.** Each round collects newly connected seeds at
   slab borders, then propagates them within each slab. The team stops when
   a round produces no new seeds.

## Reproduce the application measurements

The original 4K fixture is in the repository's [inputs directory](../inputs/).
To compare across resolutions, run `python3 scripts/make_inputs.py` from the
repository root with NumPy and Pillow installed. This creates the smaller
Earth images and the mirrored 8K image. Back in `submission/`, use the same
frame driver for each resolution:

```bash
for size in 640x360 1280x720 1920x1080 2560x1440 3840x2160 7680x4320; do
  for threads in 1 16; do
    for repeat in 1 2 3 4 5; do
      make frame WIDTH="${size%x*}" HEIGHT="${size#*x}" THREADS="$threads" TRIALS=21 \
        IMAGE="../inputs/earth-${size}.raw"
    done
  done
done
```

For the thread sweep, run 1080p and 4K with 1, 2, 4, 8, 12, and 16 workers.
Use `OMP_PLACES=cores` and `OMP_PROC_BIND=close`, which `make frame` sets
automatically. On the benchmark node, eight workers occupy the first socket
and additional workers use the second socket.

Each point in the report uses the fastest of five run medians, with 21 timed
frames per run. The matched scalar baseline uses three timed frames per run.
The separate counters and isolated kernel tests use different timing
boundaries from the full-frame measurements.

| 4K size-sweep configuration on ECE024 | Time per frame |
| --- | ---: |
| Scalar C++ with matching byte-average arithmetic | 263.7 ms |
| AVX2, one worker | 16.35 ms |
| AVX2, 16 workers | 2.04 ms |

The **129×** headline is relative to scalar C++. Within AVX2, 16 workers
provide about **8.0×** speedup over one worker. Timings vary with CPU,
compiler, affinity, and shared-machine load.

The benchmark build was based on commit
`8ae970f5f635ef8b8c0e61779affcc5d1cd7a238`, with the byte-average Gaussian
integrated into the tiled path and matched by the scalar reference. This
folder keeps those kernel loops and scheduling choices together and removes
the unused fixed-point Gaussian dependency. Earlier weighted-Gaussian
measurements describe the first fused build.

To create a source ZIP from the repository root after checkout:

```bash
git archive --format=zip --prefix=team11-canny/ \
  --output=team11-canny-submission.zip HEAD:submission
```

The ZIP includes the source, build rules, and synthetic checks. The 4K photo
remains in the parent repository; pass its path with `PHOTO` or `IMAGE`
when running from the ZIP.
