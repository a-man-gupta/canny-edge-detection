// L1 benchmark of the slab hysteresis kernel (bit masks), checked against the scalar BFS.
//
//   l1_hysteresis.x sparse|dense
//
// Input: a 256 x 8 label tile (2 KB, fits in L1) with random labels:
//   sparse  1% strong, 11% weak  (like a photo)
//   dense   5% strong, 73% weak  (long connected regions)
// Hysteresis has no fixed amount of work per pixel: it depends on the paths. We count the
// scalar reference's work: one "is it strong?" test per pixel, then for every edge pixel the
// "is it weak?" test of each neighbour and the "already an edge?" test when it is weak.
// Output per trial: mode, trial, reference ops, cycles per call, reference ops per cycle.
#include "../common/benchmark.hpp"
#include "../kernels/hysteresis/hysteresis_kernel.hpp"
#include "../reference/canny_reference.hpp"
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>

int main(int argc, char **argv) {
  if (argc != 2 || (std::strcmp(argv[1], "sparse") && std::strcmp(argv[1], "dense"))) {
    std::fprintf(stderr, "usage: %s sparse|dense\n", argv[0]);
    return 2;
  }
  const bool dense = !std::strcmp(argv[1], "dense");
  constexpr int w = 256, h = 8, n = w * h;
  std::vector<uint8_t> labels(n), expected(n);
  std::vector<size_t> queue;
  std::mt19937 rng(645);
  for (int y = 1; y < h - 1; ++y)          // border stays 0, as in the pipeline
    for (int x = 1; x < w - 1; ++x) {
      const unsigned v = rng() % 100;
      labels[y * w + x] = v < (dense ? 5 : 1) ? 2 : v < (dense ? 78 : 12) ? 1 : 0;
    }
  reference::hysteresis(labels, w, h, expected, queue);
  unsigned ops = n;
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < w; ++x)
      if (expected[y * w + x])
        for (int dy = -1; dy <= 1; ++dy)
          for (int dx = -1; dx <= 1; ++dx) {
            const int r = y + dy, c = x + dx;
            if (r >= 0 && r < h && c >= 0 && c < w) ops += 1 + (labels[r * w + c] == 1);
          }

  auto *input = static_cast<uint8_t *>(allocate_aligned(n));
  auto *out = static_cast<uint8_t *>(allocate_aligned(n));
  std::memcpy(input, labels.data(), n);
  std::vector<size_t> workspace;
  auto run = [&] { hysteresis_slab(w, h, input, out, workspace); };
  run();
  if (std::memcmp(out, expected.data(), n)) { std::puts("FAIL: edges differ from the scalar reference"); return 1; }
  std::printf("Correctness: PASS (%s tile matches the scalar BFS)\n", argv[1]);

  CoreCounter timer;
  for (int trial = 0; trial < 9; ++trial) {
    for (int i = 0; i < 100; ++i) run();
    const auto a = timer.read();
    for (int i = 0; i < 1000; ++i) run();
    const auto b = timer.read();
    if (b.running - a.running != b.enabled - a.enabled) return 3;   // counter was multiplexed
    const double cycles = double(b.cycles - a.cycles) / 1000;
    std::printf("%s,%d,%u,%.1f,%.3f\n", argv[1], trial, ops, cycles, ops / cycles);
  }
}
