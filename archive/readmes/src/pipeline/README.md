# Tiled OpenMP pipeline

1. **Distribute tiles.** A static OpenMP loop gives workers disjoint output rectangles, up to 64 rows × 320 columns. Each worker owns scratch storage. Pixels within a row are contiguous, so adjacent SIMD lanes read adjacent columns.
2. **Keep intermediates local.** Five horizontal Gaussian rows rotate in a ring. Twelve blurred rows supply ten Sobel rows. Eight interior rows feed NMS, with one gradient halo above and below. Four blurred rows carry over to the next block. Fused NMS and threshold write only byte labels to the full image.
3. **Track edges in parallel.** Once labels and their zero border are complete, workers dynamically claim short horizontal slabs and reuse a thread-local queue. A barrier makes every local edge map available before workers inspect neighboring slabs.
4. **Reconnect edges.** Workers collect seeds on both sides of each seam while the edge map is stable. They then grow the paths within disjoint slabs. The two phases repeat until every seam has settled.

At 320 columns the tall variant uses 97,152 bytes (94.88 KiB) in its three principal per-worker arrays: 68 × 480 blurred words, three 10 × 480 gradient planes, and 8 × 384 label bytes. The Gaussian ring and queues use additional heap space. Each physical core has 32 KiB L1D and 1 MiB L2. The width sweep favored 320 for filter time among the tested choices; the working set spans cache levels. The integrated pipeline has no single ALU peak because the number of queue visits depends on the input.

Historical measurements before the review fixes follow.

| Physical cores | Native 4K Apollo latency (ms) |
|---:|---:|
| 1 | 24.629 |
| 2 | 13.532 |
| 4 | 7.791 |
| 8 | 4.579 |
| 16 | 2.735 |

The driver times the whole pipeline, including seam propagation. Worker scratch grows on demand and is reused after warmup. Sixteen cores span two sockets.

[Source](canny_tiled.cpp) · [Worker assembly](../../assembly/tiled.asm) · [Latency graph](../../benchmarks/fusion/audit/Canny-latency-by-size-bars.png) · [Scaling plots and worked examples](../../benchmarks/fusion/audit/Canny-performance.pdf).

### Working-tree comparison on ECE024

Baseline e4dd164. Two order-reversed rounds, nine timed calls per case and round.
Inputs are the 1080p portrait and the native 4K Apollo crop. Scalar label and edge checks passed.

| Image | Physical cores | Baseline ms | Working tree ms | Speedup |
|---|---:|---:|---:|---:|
| 1080p | 1 | 5.362 | 4.416 | 1.21× |
| 1080p | 8 | 1.030 | 0.808 | 1.28× |
| 1080p | 16 | 0.771 | 0.739 | 1.04× |
| 4K | 1 | 19.161 | 17.817 | 1.08× |
| 4K | 8 | 3.618 | 3.208 | 1.13× |
| 4K | 16 | 2.736 | 2.225 | 1.23× |

At 4K/16 the working tree spent 1.077 ms filtering and 1.147 ms tracking.
These numbers measure the combined changes. The benchmark now first-touches
image and output buffers in parallel before timing. NUMA placement depends on
the caller, affinity and host policy. The earlier [halo experiment](../../benchmarks/fusion/results/halo-native4k.md)
found a single-core regression from saving Sobel halo rows, so this build recomputes them.
