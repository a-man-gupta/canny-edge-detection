// Standalone L1 timing of one Sobel pass worth of Gaussian work (8 new blurred rows of a 320-column tile),
// current Q15 ring (expand + horiz + vert_u16 per row) vs the vpavgb kernel. Core cycles from perf.
//   usage: gaussian_avg_bench.x [calls per trial] [trials] [both|q15|avg]   (one kernel alone: for perf stat)
#include "../../../src/kernels/gaussian/gaussian_kernel.hpp"
#include "../kernels/gaussian/gaussian_avg.hpp"
#include "../perf_counter.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifndef AVG_BENCH_ROWS
#define AVG_BENCH_ROWS 8
#endif
constexpr int ROWS = AVG_BENCH_ROWS;
static_assert(ROWS == 8 || ROWS == 12, "expected an interior tile pass");            // new blurred rows per Sobel pass
constexpr int NEED = 354;          // Sobel input columns per row (useful output)
constexpr int Q15_COLS = 368;      // what the pipeline asks the Q15 kernel for: ceil16(358)
constexpr int AVG_COLS = 384;      // what it asks the vpavgb kernel for: ceil32(354)
constexpr int STRIDE = 480;

int main(int argc, char** argv) {
  const int calls = argc > 1 ? std::atoi(argv[1]) : 200000, trials = argc > 2 ? std::atoi(argv[2]) : 9;
  alignas(64) static uint8_t img[ROWS + 4][512];
  alignas(64) static uint16_t out[ROWS * STRIDE];
  for (int r = 0; r < ROWS + 4; ++r)
    for (int c = 0; c < 512; ++c) img[r][c] = uint8_t((r * 37 + c * 11 + (c * c >> 3)) & 255);

  GaussQ15 q = gaussian_q15(1.0f);
  GaussianWork* work = gaussian_work_create(Q15_COLS + 64);
  PerfCounter pc;

  // Current pipeline per pass: for each new row, expand + horizontal one image row into the ring,
  // then vertical of the five ring rows into Sobel's uint16 input.
  auto q15_pass = [&](int i) {
    for (int r = 0; r < ROWS; ++r) {
      int16_t* s = gaussian_scratch(work);
      gaussian_expand_row(img[(r + i) % (ROWS + 4)], s, Q15_COLS);
      gaussian_horiz_row(s, gaussian_ring_row(work, r % 5), Q15_COLS, q);
      const int16_t* rows[5];
      for (int k = 0; k < 5; ++k) rows[k] = gaussian_ring_row(work, (r + k) % 5);
      gaussian_vert_row_u16(rows, out + r * STRIDE, NEED, q);
    }
  };
  // vpavgb per pass: one call, 12 input rows -> 8 blurred rows.
  const uint8_t* rows[ROWS + 4];
  for (int r = 0; r < ROWS + 4; ++r) rows[r] = img[r];
  auto avg_pass = [&](int) { gaussian_avg_kernel(rows, ROWS, out, AVG_COLS); };

  // The first valid output is centered two rows and two columns inside the input.
  avg_pass(0);
  std::vector<uint8_t> expected((ROWS + 4) * 512);
  gaussian_avg_ref(512, ROWS + 4, img[0], expected.data());
  for (int y = 0; y < ROWS; ++y)
    for (int x = 0; x < NEED; ++x)
      if (out[y * STRIDE + x] != expected[(y + 2) * 512 + x + 2]) return 1;

  auto time = [&](const char* name, auto&& pass) {
    for (int i = 0; i < calls / 10; ++i) pass(i);                    // warm up
    std::vector<double> cyc, ghz;
    for (int t = 0; t < trials; ++t) {
      auto a = pc.read_now();
      for (int i = 0; i < calls; ++i) pass(i);
      auto b = pc.read_now();
      PerfDelta d(a, b);
      cyc.push_back(d.cycles / calls);
      ghz.push_back(d.ghz);
    }
    std::sort(cyc.begin(), cyc.end());
    const double px = double(ROWS) * NEED;
    std::printf("%-8s cycles/pass median %.1f (min %.1f max %.1f)  cycles per useful pixel %.3f  ~%.2f GHz\n",
                name, cyc[cyc.size() / 2], cyc.front(), cyc.back(), cyc[cyc.size() / 2] / px, ghz[0]);
    return cyc[cyc.size() / 2];
  };
  const char* which = argc > 3 ? argv[3] : "both";
  if (std::strcmp(which, "q15") == 0) { time("q15", q15_pass); return 0; }
  double a = std::strcmp(which, "avg") == 0 ? 0 : time("q15", q15_pass);
  double b = time("vpavgb", avg_pass);
  if (a > 0) std::printf("speedup vpavgb vs q15: %.2fx\n", a / b);
  // vpavgb peak: 2 vpavgb per cycle. Per 32 columns: 4 setup rows x 8 + 2 setup Y x 2 + ROWS x 12.
  const double avg_ops = double(AVG_COLS / 32) * (4 * 8 + 2 * 2 + ROWS * 12);
  // Executed ops: every vpavgb does 32 byte averages. Peak = 2 vpavgb/cycle (ports 0 and 1) x 32 = 64 ops/cycle.
  std::printf("vpavgb: %.0f instructions per pass, %.1f executed ops/cycle = %.1f%% of the 64 ops/cycle peak\n",
              avg_ops, avg_ops * 32 / b, 100 * avg_ops * 32 / b / 64);
  gaussian_work_destroy(work);
  std::printf("checksum %u\n", unsigned(out[5] + out[STRIDE + 7]));
}
