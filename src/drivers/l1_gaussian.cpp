// L1 benchmark of the Gaussian kernel exactly as one pipeline pass uses it.
//
// One call = 12 blurred rows in steady state: for each row, expand + horizontal for ONE new image
// row (into the 5-row ring), then the vertical pass into a uint16 row. Widths are the pipeline's:
// 368 Gaussian columns -> 354 blurred columns (23 vectors of 16).
// Every buffer it touches is in L1 (checked: the run stops if the touched lines exceed L1),
// so the number isolates the kernel from the memory hierarchy.
//
// Work counted: 7 vector ops per 16 outputs per pass (2 pair adds, 3 multiplies, 2 sum adds),
// two passes -> 14 lane operations per output lane. Peak for that work: 3 mul on ports 0/1 and
// 4 add on ports 0/1/5 -> max(3/2, 7/3) = 7/3 cycles per 7*16 ops = 48 ops/cycle.
//
//   l1_gaussian.x [RUNS] [TRIALS]        env CANNY_RAW_EVENT=0xUUEE counts a raw PMU event too
#include "l1_rows.hpp"
#include "../kernels/gaussian/gaussian_kernel.hpp"
#include "../reference/canny_reference.hpp"
#include <random>

int main(int argc, char **argv) {
  uint64_t runs; int trials;
  arguments(argc, argv, runs, trials);
  constexpr int ROWS = 12, GAUSS_COLS = 368, OUT_COLS = 354, IN_ROWS = ROWS + 4;
  constexpr int VECTORS = (OUT_COLS + 15) / 16;   // 23 vectors per row, both passes
  alignas(64) static uint8_t image[IN_ROWS][512];
  alignas(64) static uint16_t blur[ROWS][480];
  std::mt19937 rng(645);
  for (auto &row : image) for (auto &v : row) v = uint8_t(rng());
  GaussianWork *work = gaussian_work_create(GAUSS_COLS);
  const GaussQ15 q = gaussian_q15(1.0f);

  // Same calls as filter_tile() in steady state: each blurred row needs ONE new image row
  // (expand + horizontal into the next ring slot) and one vertical pass over the 5 ring rows.
  // `next` keeps counting across calls, so the ring keeps rotating like in a real tile.
  long next = 0;
  auto step = [&](int j) {
    int16_t *temp = gaussian_scratch(work);
    gaussian_expand_row(image[next % IN_ROWS], temp, GAUSS_COLS);
    gaussian_horiz_row(temp, gaussian_ring_row(work, int(next % 5)), GAUSS_COLS, q);
    ++next;
    if (j < 0) return;   // priming: the first 4 ring rows have no output yet
    const int16_t *rows[5];
    for (int i = 0; i < 5; ++i) rows[i] = gaussian_ring_row(work, int((next - 5 + i) % 5)) + 2;   // column 2 = first output
    gaussian_vert_row_u16(rows, blur[j], OUT_COLS, q);
  };
  for (int i = 0; i < 4; ++i) step(-1);
  auto run = [&] { for (int j = 0; j < ROWS; ++j) step(j); };

  // ==================== CORRECTNESS: compare with the scalar reference ====================
  run();
  {
    // The scalar reference blurs the 16 x 368 strip; rows 2..13 and columns 2..355 are interior
    // (every tap inside the strip), which is what the pipeline uses from this call.
    std::vector<uint8_t> strip(IN_ROWS * GAUSS_COLS), out(strip.size());
    for (int y = 0; y < IN_ROWS; ++y) std::memcpy(&strip[y * GAUSS_COLS], image[y], GAUSS_COLS);
    reference::gaussian(GAUSS_COLS, IN_ROWS, strip.data(), out.data(), q);
    for (int j = 0; j < ROWS; ++j)
      for (int x = 0; x < OUT_COLS - 2; ++x)
        if (blur[j][x] != out[(j + 2) * GAUSS_COLS + x + 2]) { std::printf("FAIL row %d col %d\n", j, x); return 1; }
    std::puts("Correctness: PASS (12 blurred rows match the scalar reference)");
  }
  if (std::getenv("CHECK_ONLY")) return 0;

  // ==================== TIMING ====================
  HotLines hot;
  for (auto &row : image) hot.row(row, GAUSS_COLS);
  for (auto &row : blur) hot.row(row, 2 * VECTORS * 16);
  hot.row(gaussian_scratch(work) - 2, 2 * (GAUSS_COLS + 4));
  for (int i = 0; i < 5; ++i) hot.row(gaussian_ring_row(work, i), 2 * GAUSS_COLS);
  const int lane_ops = 14 * 16 * VECTORS * ROWS;   // both passes, every vector computed
  std::printf("Gaussian: %d blurred rows x %d columns per call (one pipeline pass, first pass). "
              "Peak for the weighted sums: 48 lane-ops/cycle.\n", ROWS, OUT_COLS);
  measure_rows(run, hot, ROWS * VECTORS * 16, lane_ops, runs, trials);
  gaussian_work_destroy(work);
}
