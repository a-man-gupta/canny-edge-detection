// Whole-frame benchmark and correctness check.
//
//   canny_frame.x WIDTH HEIGHT THREADS TRIALS INPUT [EDGES_OUT]
//
//   INPUT      a raw 8-bit grayscale file of exactly WIDTH*HEIGHT bytes, or one of the
//              synthetic patterns: noise | ramp | flat
//   THREADS    OpenMP workers for the fast pipeline (the baseline is always one thread)
//   TRIALS     timed frames of the fast pipeline (after one warm-up frame); the median is reported
//   EDGES_OUT  optional: write the final 0/255 edge map here
//   env BASELINE_TRIALS  scalar baseline runs (default 3, median reported; 0 = check only once)
//
// Every frame of the fast pipeline (warm-up included) is compared byte for byte with the scalar
// baseline's labels AND final edges. Any difference prints FAIL and exits with status 1.
//
// Output, one line per trial, then a summary:
//   trial TOTAL_MS FILTER_MS TRACK_MS
//   RESULT w=.. h=.. threads=.. baseline_ms=.. filter_ms=.. track_ms=.. total_ms=.. speedup=.. exact
#include "../pipeline/canny_tiled.hpp"
#include "../reference/canny_reference.hpp"
#include <omp.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <random>
#include <vector>

using Bytes = std::vector<uint8_t>;
constexpr int LOW = 60, HIGH = 120;   // double-threshold values used for every result

static double median(std::vector<double> v) {
  std::sort(v.begin(), v.end());
  return v[v.size() / 2];
}

int main(int argc, char **argv) {
  if (argc < 6 || argc > 7) {
    std::fprintf(stderr, "usage: %s WIDTH HEIGHT THREADS TRIALS INPUT|noise|ramp|flat [EDGES_OUT]\n", argv[0]);
    return 2;
  }
  const int w = std::atoi(argv[1]), h = std::atoi(argv[2]), threads = std::atoi(argv[3]), trials = std::atoi(argv[4]);
  if (w < 5 || h < 5 || threads < 1 || trials < 1) return 2;
  const char *env = std::getenv("BASELINE_TRIALS");
  const int baseline_trials = env ? std::atoi(env) : 3;
  omp_set_dynamic(0);
  omp_set_num_threads(threads);

  // ==================== INPUT ====================
  Bytes src(size_t(w) * h);
  const bool noise = !std::strcmp(argv[5], "noise"), flat = !std::strcmp(argv[5], "flat"),
             ramp = !std::strcmp(argv[5], "ramp");
  if (noise || flat || ramp) {
    std::mt19937 rng(18645);
    for (int y = 0; y < h; ++y)
      for (int x = 0; x < w; ++x)
        src[size_t(y) * w + x] = noise ? rng() % 256 : flat ? 87 : (x / 23 + y / 17) % 2 * 160 + (x + y) % 64;
  } else {
    std::ifstream file(argv[5], std::ios::binary);
    if (!file.read(reinterpret_cast<char *>(src.data()), src.size()) || file.peek() != EOF) {
      std::fprintf(stderr, "expected exactly %d x %d bytes in %s\n", w, h, argv[5]);
      return 2;
    }
  }

  // ==================== BASELINE (scalar, one thread) ====================
  const GaussQ15 q = gaussian_q15(1.0f);
  Bytes expected_labels(src.size()), expected_edges(src.size());
  std::vector<double> baseline;
  for (int i = 0; i < std::max(1, baseline_trials); ++i) {
    const double t0 = omp_get_wtime();
    reference::canny(src, expected_labels, expected_edges, w, h, q, LOW, HIGH);
    baseline.push_back((omp_get_wtime() - t0) * 1000);
  }
  const double baseline_ms = baseline_trials > 0 ? median(baseline) : 0;

  // ==================== FAST PIPELINE ====================
  // First touch from the worker that will own the rows, so pages land near that core.
  std::unique_ptr<uint8_t[]> input(new uint8_t[src.size()]), labels(new uint8_t[src.size()]), edges(new uint8_t[src.size()]);
#pragma omp parallel for schedule(static)
  for (int y = 0; y < h; ++y) {
    const size_t o = size_t(y) * w;
    std::memcpy(input.get() + o, src.data() + o, w);
    std::memset(labels.get() + o, 0, w);
    std::memset(edges.get() + o, 0, w);
  }
  struct Sample { double total, filter, track; };
  std::vector<Sample> samples;
  for (int i = -1; i < trials; ++i) {   // i = -1 is the warm-up frame
    double filter_ms, track_ms;
    canny_tiled(input.get(), labels.get(), edges.get(), w, h, LOW, HIGH, filter_ms, track_ms);
    for (int k = 0; k < 2; ++k) {
      const Bytes &want = k ? expected_edges : expected_labels;
      const uint8_t *got = k ? edges.get() : labels.get();
      const auto bad = std::mismatch(want.begin(), want.end(), got);
      if (bad.first != want.end()) {
        const size_t p = bad.first - want.begin();
        std::fprintf(stderr, "FAIL %s at (%zu, %zu): got %u, expected %u\n", k ? "edges" : "labels", p % w, p / w,
                     got[p], want[p]);
        return 1;
      }
    }
    if (i >= 0) samples.push_back({filter_ms + track_ms, filter_ms, track_ms});
  }
  if (argc == 7) {
    std::ofstream out(argv[6], std::ios::binary);
    if (!out.write(reinterpret_cast<const char *>(edges.get()), src.size())) return 1;
  }

  // ==================== REPORT ====================
  for (const Sample &s : samples) std::printf("trial %.4f %.4f %.4f\n", s.total, s.filter, s.track);
  std::sort(samples.begin(), samples.end(), [](const Sample &a, const Sample &b) { return a.total < b.total; });
  const Sample m = samples[samples.size() / 2];
  std::printf("RESULT w=%d h=%d threads=%d baseline_ms=%.3f filter_ms=%.4f track_ms=%.4f total_ms=%.4f speedup=%.1f exact\n",
              w, h, threads, baseline_ms, m.filter, m.track, m.total, baseline_ms > 0 ? baseline_ms / m.total : 0.0);
}
