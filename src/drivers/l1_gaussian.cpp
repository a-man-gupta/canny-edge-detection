// L1 benchmark of the Gaussian kernel exactly as one pipeline pass uses it.
//
// One call produces 8 or 12 rows of 354 valid pixels from 368-column input rows.
// Four horizontal history rows carry over between calls. The warm working set is checked below.
//
// Work counted: 7 vector ops per 16 outputs per pass (2 pair adds, 3 multiplies, 2 sum adds),
// two passes -> 14 useful operations per valid pixel. SIMD padding is excluded. Peak for that work: 3 mul on ports 0/1 and
// 4 add on ports 0/1/5 -> max(3/2, 7/3) = 7/3 cycles per 7*16 ops = 48 ops/cycle.
//
//   l1_gaussian.x [RUNS] [TRIALS] [8|12]        env CANNY_RAW_EVENT=0xUUEE counts a raw PMU event too
#include "l1_rows.hpp"
#include "../kernels/gaussian/gaussian_kernel.hpp"
#include "../reference/canny_reference.hpp"
#include <random>

template<int ROWS>
static int benchmark(int argc, char **argv) {
  uint64_t runs; int trials;
  arguments(argc == 4 ? 3 : argc, argv, runs, trials);
  constexpr int GAUSS_COLS = 368, OUT_COLS = 354, IN_ROWS = ROWS + 4;
  constexpr int VECTORS = (OUT_COLS + 15) / 16;   // 23 vectors per row, both passes
  alignas(64) static uint8_t image[IN_ROWS][512];
  alignas(64) static uint16_t blur[ROWS][480];
  std::mt19937 rng(645);
  for (auto &row : image) for (auto &v : row) v = uint8_t(rng());
  GaussianWork *work = gaussian_work_create(GAUSS_COLS);
  const GaussQ15 q = gaussian_q15(1.0f);

  GaussianBand band;
  for (int i = 0; i < 4; ++i)
    gaussian_horizontal_crop(work, image[i], GAUSS_COLS, 2, OUT_COLS,
                             band.history + i * GaussianBand::history_pitch, q);
  int next = 4;
  auto run = [&]() {
    const uint8_t* rows[ROWS];
    for (int i = 0; i < ROWS; ++i) rows[i] = image[(next + i) % IN_ROWS];
    gaussian_band_rows(band, rows, ROWS, blur[0], q);
    next = (next + ROWS) % IN_ROWS;
  };
  // ==================== CORRECTNESS: compare with the scalar reference ====================
  run();
  {
    // The scalar reference blurs the input strip; the checked rows and columns are interior
    // (every tap inside the strip), which is what the pipeline uses from this call.
    std::vector<uint8_t> strip(IN_ROWS * GAUSS_COLS), out(strip.size());
    for (int y = 0; y < IN_ROWS; ++y) std::memcpy(&strip[y * GAUSS_COLS], image[y], GAUSS_COLS);
    reference::gaussian(GAUSS_COLS, IN_ROWS, strip.data(), out.data(), q);
    for (int j = 0; j < ROWS; ++j)
      for (int x = 0; x < OUT_COLS; ++x)
        if (blur[j][x] != out[(j + 2) * GAUSS_COLS + x + 2]) { std::printf("FAIL row %d col %d\n", j, x); return 1; }
    std::printf("Correctness: PASS (%d blurred rows match the scalar reference)\n", ROWS);
  }
  if (std::getenv("CHECK_ONLY")) { gaussian_work_destroy(work); return 0; }

  // ==================== TIMING ====================
  HotLines hot;
  for (auto &row : image) hot.row(row, GAUSS_COLS);
  for (auto &row : blur) hot.row(row, 2 * VECTORS * 16);
  hot.row(band.history, sizeof(band.history));
  hot.row(band.expanded, sizeof(band.expanded));
  // Fourteen useful integer operations per valid output across both passes.
  const int pixels = ROWS * OUT_COLS;
  const int lane_ops = 14 * pixels;
  std::printf("Gaussian: %d blurred rows x %d columns per call (one pipeline pass). "
              "Peak for the weighted sums: 48 lane-ops/cycle.\n", ROWS, OUT_COLS);
  measure_rows(run, hot, pixels, lane_ops, runs, trials);
  gaussian_work_destroy(work);
  return 0;
}

int main(int argc, char **argv) {
  if (argc <= 3 || (argc == 4 && std::strcmp(argv[3], "12") == 0)) return benchmark<12>(argc, argv);
  if (argc == 4 && std::strcmp(argv[3], "8") == 0) return benchmark<8>(argc, argv);
  std::fprintf(stderr, "Usage: %s [runs] [trials] [8|12]\n", argv[0]);
  return 2;
}
