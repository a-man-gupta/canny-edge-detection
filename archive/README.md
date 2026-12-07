# Archive

Nothing in this folder is built by the Makefile. It is kept so the history of the project can still be read.

- **`src/kernels/gaussian/`**
  - `gaussian_avg.*`: the byte-average (`vpavgb`) Gaussian. It is faster (46.4 of 64 ops/cycle) but not bit-exact with the weighted filter. The report discusses it under future directions.
  - `detail/`: the AVX-512 whole-image Gaussian experiments.
- **`src/pipeline/canny_tiled_old.cpp`**: the earlier pipeline. It has the `row`/`morton`/`staged` comparison modes and both Gaussians.
- **`src/drivers/`**: the earlier drivers, including MPI, the per-stage drivers and the vpavgb benchmarks.
- **`src/legacy/`, `src/tests/`, `src/kernels/threshold/`**: the milestone-2 kernels and their unit tests. The threshold is now fused into NMS.
- **`src/canny_scalar.cpp`**: the original floating-point scalar Canny program.
- **`benchmarks/`, `scripts/`, `assembly/`, `docs/`**: earlier experiments, logs, disassembly and write-ups. Some numbers in the final report come from here; the report labels them "earlier build".
- **`inputs/`**: the portrait photo used before the Earth photo.
- **`readmes/`**: the per-folder READMEs of the old layout.
