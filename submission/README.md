# Canny edge detection

CMU 18-645, Team 11 (Pranav Kumara, Aman Gupta, Krish Patel)

The final submission uses an AVX2 byte-average Gaussian, Sobel, and fused
non-maximum suppression and thresholding. OpenMP runs the filters on tiles,
then tracks edges across horizontal slabs.

## Build and run

On **ECE024**, use GCC 8.5 and OpenMP. From the repository root:

```bash
cd submission
make -j8
make check
make frame THREADS=16
```

`make check` compares labels and edges against scalar C++ on 24 synthetic
cases and the 4K Earth image when available. `make frame` uses
`../inputs/earth-3840x2160.raw` by default. For a copy of this folder on its
own, set `PHOTO=/path/to/earth.raw` to include the 4K image in both commands.

Run another input directly:

```bash
./build/canny_frame.x 640 480 4 3 ramp edges.raw
```

The arguments are `WIDTH HEIGHT THREADS TRIALS INPUT [EDGES_OUT]`. Use a raw
8-bit grayscale file of exactly `WIDTH × HEIGHT` bytes, or `flat`, `ramp`,
or `noise`. The optional output is one byte per pixel (0 or 255).
A `RESULT ... exact` line means the labels and edge map both matched.

## Code map

| File | Role |
| --- | --- |
| [Gaussian](src/kernels/gaussian/) | Separable 5×5 blur using `vpavgb`. |
| [Sobel](src/kernels/sobel/) | Reuses row sums and differences to compute `Gx`, `Gy`, and magnitude. |
| [NMS](src/kernels/nms/) | Suppresses non-peaks and writes 0/1/2 labels at thresholds 60 and 120. |
| [Hysteresis](src/kernels/hysteresis/) | Tracks edges with bit masks and finds seeds across slab borders. |
| [Pipeline](src/pipeline/) | Filters 64×320 tiles, then schedules tracking slabs and seam rounds. |
| [Reference](src/reference/canny_reference.hpp) | Scalar C++ with matching rounding and border rules. |
| [Frame driver](src/drivers/canny_frame.cpp) | Runs and times the pipeline, then checks its output. |

One filter pass uses 12 blurred rows to produce 10 gradient rows and 8 label
rows. Four blurred rows carry into the next pass.

## Measurements

4K size sweep on ECE024, using the byte-average build:

| Configuration | ms/frame |
| --- | ---: |
| Matched scalar C++ | 263.7 |
| AVX2, 1 worker | 16.35 |
| AVX2, 16 workers | 2.04 |

For each size and worker count, the report uses the fastest of five run
medians, with 21 timed frames per run after warm-up. Use
[`scripts/make_inputs.py`](../scripts/make_inputs.py) from the repository root
to generate the other resolutions. Then set `WIDTH`, `HEIGHT`, `THREADS`,
and `IMAGE` when you run `make frame` in `submission/`. For the thread sweep,
use 1, 2, 4, 8, 12, and 16 workers at 1080p and 4K.

## Submission ZIP

From the repository root:

```bash
git archive --format=zip --prefix=team11-canny/ \
  --output=team11-canny-submission.zip HEAD:submission
```
