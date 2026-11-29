# Drivers

Start with `driver_tiled.cpp` for the final OpenMP pipeline and scalar validation. `driver_mpi.cpp` is the MPI experiment. The other drivers measure individual stages. From the repository root run `make fusion FUSION_IMAGE=noise` for the full pipeline, or `make check` for the standalone Sobel and NMS checks.

## Native image and kernel report

From the repository root on ECE024 run `make report CORES=1,4,8,16 TRIALS=7`.
The driver uses one logical CPU per physical core, filling the first socket first.
It reads `photo-1920.raw` and `canny-apollo-native4k.raw` from `INPUTS` (default
`canny-fusion-inputs`). Image decoding, scalar verification and first-touch initialization
are outside the pipeline timer. Every timed image is checked against the scalar labels and edges.

The first table times standalone single-core L1 kernels using hardware core cycles.
Peak is the corresponding execution-port model from `benchmarks/final/matched/README.md`.
The Gaussian image kernel differs from the row functions in the fused pipeline.
Hysteresis has separate sparse and dense fixtures. All hot pixel operations are integer.
The second table reports measured filter, tracking and total wall time on each photo.
For stage attribution run `python3 scripts/bench_report.py --cores 8 --stages`.
Its extra instrumented run sums worker time for each stage, including halo work.

Run `make bench-ab BASE=HEAD CORES=1,8,16 TRIALS=7` to compare uncommitted code
to the checked-in version. After a commit use `BASE=HEAD^`. Each case runs in both
orders and reports the mean of two trial medians for each revision.

The A/B check finishes all cases and exits with a failure if any mean latency exceeds the baseline by more than 5%. Set `MAX_REGRESSION_PCT=0` for a strict comparison or choose a tolerance suitable for the host.
