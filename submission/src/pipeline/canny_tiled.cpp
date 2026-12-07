// The fused, tiled, parallel Canny pipeline. Overview and sizes: canny_tiled.hpp.
#include "canny_tiled.hpp"
#include "../kernels/gaussian/gaussian_avg.hpp"
#include "../kernels/sobel/kernel_sobel.hpp"
#include "../kernels/nms/kernel_nms.hpp"
#include "../kernels/hysteresis/hysteresis_kernel.hpp"
#include <algorithm>
#include <cstring>
#include <immintrin.h>
#include <memory>
#include <omp.h>
#include <stdexcept>
#include <vector>

namespace {
// ==================== SIZES ====================
constexpr int TILE_COLS = 320;                 // label columns per tile (5 NMS steps of 64)
constexpr int TILE_ROWS = 64;                  // label rows per tile
constexpr int PASS_ROWS = SOBEL_ROWS - 2;      // label rows per pass: 10 Sobel rows - 2 halo = 8
constexpr int BLUR_ROWS = TILE_ROWS + 4;       // blurred rows one tile needs: 64 + 2 above + 2 below
constexpr int PREFETCH_ROWS = PASS_ROWS;       // prefetch image rows one pass ahead
constexpr int PAD_STRIDE = 448;                // vpavgb Gaussian: one padded edge-tile input row
static_assert(GAUSS_AVG_OUT_STRIDE == SOBEL_IN_STRIDE && (SOBEL_ROWS + 2) % 4 == 0 && PASS_ROWS % 4 == 0, "vpavgb layout");
static_assert(PASS_ROWS == 8 && TILE_ROWS % PASS_ROWS == 0, "a tile is a whole number of passes");
static_assert(TILE_COLS % 64 == 0 && (TILE_COLS + 2 + 31) / 32 * 32 <= SOBEL_MAX_WIDTH, "tile must fit the Sobel buffer");

// ==================== PER-WORKER BUFFERS ====================
// Allocated once per OpenMP worker (thread_local) and reused for every tile it runs, so no
// two cores ever write the same buffer.
//
//   pad       vpavgb Gaussian: edge-tile input rows with mirrored columns (interior tiles read the image)
//   blur      68 blurred rows x 480 uint16 (Sobel's input for the whole tile)       = 65,280 B
//             Pass p uses rows 8p .. 8p+11, so the 4 rows shared by two passes are never copied.
//   gradient  M, Gx, Gy planes, 10 rows x 480 int16 each                            = 28,800 B
//   labels    8 rows x 384 bytes, used only for partial tiles at the right/bottom edge
// What one Sobel step touches: 12 blurred rows x 12 lines + 30 gradient rows x 11 lines =
// 474 cache lines, below the 512 lines of L1. The 480-element pitch (15 lines) spreads the row
// starts over all 64 sets, so at most 9 lines want any one set.
struct Scratch {
  alignas(64) uint16_t blur[BLUR_ROWS * SOBEL_IN_STRIDE]{};
  alignas(64) int16_t gradient[3 * SOBEL_PLANE]{};
  alignas(64) uint8_t labels[PASS_ROWS * SOBEL_MAX_WIDTH]{};
  // vpavgb Gaussian, edge tiles only: input rows with the columns outside the image reflected in.
  alignas(64) uint8_t pad[(SOBEL_ROWS + 6) * PAD_STRIDE]{};
};

// Mirror a row index into the image without repeating the edge row: -1 -> 1, h -> h - 2.
int reflect(int y, int h) {
  const int period = 2 * (h - 1);
  int t = y % period;
  if (t < 0) t += period;
  return std::min(t, period - t);
}

// Ask the CPU to start loading `bytes` bytes at p into L1 (one request per 64-byte line).
void prefetch(const uint8_t *p, int bytes) {
  for (int c = 0; c < bytes; c += 64) _mm_prefetch(reinterpret_cast<const char *>(p + c), _MM_HINT_T0);
  _mm_prefetch(reinterpret_cast<const char *>(p + bytes - 1), _MM_HINT_T0);
}

/// Fill row_count blurred rows in this worker's Sobel input, starting at first_row.
/// The 5x5 byte-average Gaussian reads row_count + 4 source rows. Interior tiles read
/// the image directly. At the image border we supply the missing neighbors.
void blur_avg_rows(const uint8_t *image, int w, int h, int x, int y, int first_row, int row_count,
                   int input_cols, Scratch &scratch) {
    const int vector_width = (input_cols + 31) / 32 * 32;
    const bool inside_image = x - 4 >= 0 && x + vector_width <= w;       // no column of the window leaves the image
    const uint8_t *rows[SOBEL_ROWS + 6];
    for (int i = 0; i < row_count + 4; ++i) {
        const uint8_t *src = image + size_t(reflect(y - 4 + first_row + i, h)) * w;
        if (inside_image) {
            rows[i] = src + (x - 4);
            continue;
        }
        // Edge tile: copy the columns inside the image, mirror the few outside (column -c -> c, w-1+c -> w-1-c).
        uint8_t *p = scratch.pad + i * PAD_STRIDE;
        const int left = x - 4, copy_begin = std::max(0, left), copy_end = std::min(w, left + vector_width + 4);
        std::memcpy(p + (copy_begin - left), src + copy_begin, copy_end - copy_begin);
        for (int c = left; c < copy_begin; ++c) p[c - left] = src[-c];
        for (int c = copy_end; c < left + vector_width + 4; ++c) p[c - left] = src[std::max(0, 2 * (w - 1) - c)];
        rows[i] = p;
    }
    // Request the next pass's input while the current rows are still hot.
    const int first_col = std::max(0, x - 4);
    const int prefetch_bytes = std::min(w - first_col, vector_width + 4);
    for (int i = row_count + 4; i < row_count + 4 + PREFETCH_ROWS; ++i) {
        const int source_row = reflect(y - 4 + first_row + i, h);
        prefetch(image + size_t(source_row) * w + first_col, prefetch_bytes);
    }
    gaussian_avg_kernel(rows, row_count, scratch.blur + first_row * SOBEL_IN_STRIDE, vector_width);
    // Sobel reads the nearest blurred pixel outside the image: repeat the first/last row,
    // columns left/right of the image repeat the edge pixel.
    const int col_begin = std::max(0, 2 - x), col_end = std::min(input_cols, w - x + 2);
    for (int j = first_row; j < first_row + row_count; ++j) {
        uint16_t *dst = scratch.blur + j * SOBEL_IN_STRIDE;
        const int row = y - 2 + j;
        if (row < 0 || row >= h) {
            const int nearest = std::clamp(row, 0, h - 1) - (y - 2);
            std::copy_n(scratch.blur + nearest * SOBEL_IN_STRIDE, input_cols, dst);
        }
        std::fill(dst, dst + col_begin, dst[col_begin]);
        std::fill(dst + col_end, dst + input_cols, dst[col_end - 1]);
    }
}

/// Write the tile's suppressed, weak and strong labels into out at image position (x, y).
/// One worker runs Gaussian, Sobel and NMS with thresholding using its own scratch.
/// Each full pass writes eight label rows. The next pass reuses four blurred rows.
void filter_tile(const uint8_t *image, uint8_t *out, int w, int h, int x, int y,
          int width, int height, int low, int high, Scratch &scratch) {
    // Work backward from the label width to include the neighbors each stage reads.
    const int nms_cols = (width + 63) / 64 * 64;                // NMS works in 64-column steps
    const int sobel_cols = (nms_cols + 2 + 31) / 32 * 32;       // + NMS halo, in 32-column steps
    const int input_cols = sobel_cols + 2;                      // + Sobel halo

    // Each pass produces eight label rows.
    for (int row_offset = 0; row_offset < height; row_offset += PASS_ROWS) {
        // First pass: all 12 rows. Later passes: the 8 new rows (4 are shared with the pass before).
        const int first_new = row_offset == 0 ? 0 : row_offset + 4;
        const int new_count = row_offset == 0 ? SOBEL_ROWS + 2 : PASS_ROWS;
        blur_avg_rows(image, w, h, x, y, first_new, new_count, input_cols, scratch);

        sobel_kernel(scratch.blur + row_offset * SOBEL_IN_STRIDE, scratch.gradient, sobel_cols);
        // Gradient row 0 is the halo above the first label; label column 0 is Sobel column 1.
        // Classify every interior row in one pass: NMS and both thresholds write 0/1/2.
        const int16_t *magnitude = scratch.gradient + 1;
        const int16_t *gx = magnitude + SOBEL_OUT_STRIDE + SOBEL_PLANE;
        const int16_t *gy = gx + SOBEL_PLANE;
        const int label_rows = std::min(PASS_ROWS, height - row_offset);
        // Full blocks write labels in place. For a partial block, copy only valid pixels from scratch.
        const bool direct = width == nms_cols && label_rows == PASS_ROWS;
        auto *label_output = direct ? out + size_t(y + row_offset) * w + x : scratch.labels;
        const int stride = direct ? w : nms_cols;
        nms_labels_eight_rows(magnitude, SOBEL_OUT_STRIDE, gx, gy, SOBEL_OUT_STRIDE,
                              label_output, stride, nms_cols, low, high);
        if (!direct)
            for (int k = 0; k < label_rows; ++k)
                std::memcpy(out + size_t(y + row_offset + k) * w + x, label_output + size_t(k) * stride, width);
    }
}

// Rows [first, end) of slab s out of `slabs` equal slabs.
inline int slab_begin(int s, int slabs, int h) { return int(int64_t(s) * h / slabs); }
}  // namespace

// =====================================================================================
// Whole frame.
// =====================================================================================
void canny_tiled(const uint8_t *image, uint8_t *labels, uint8_t *edges, int w, int h,
                 int low, int high, double &filter_ms, double &track_ms) {
  if (w < 5 || h < 5 || low < 0 || high <= low || high > 32767)
    throw std::invalid_argument("canny_tiled: need w, h >= 5 and 0 <= low < high <= 32767");
  const double start = omp_get_wtime();
  const int workers = std::min(h, omp_get_max_threads());
  // Two slabs per worker: edge density varies across a photo, smaller slabs balance better.
  const int slabs = workers == 1 ? 1 : std::min(workers * 2, std::max(1, h / 32));
  std::vector<std::vector<size_t>> seams(slabs);
  int active = 0;
  // Labels cover rows/columns 1 .. h-2 / w-2: the one-pixel image border stays 0.
  const int tiles_across = (w - 3) / TILE_COLS + 1;
  const int tiles_down = (h - 3) / TILE_ROWS + 1;

#pragma omp parallel num_threads(workers)
  {
    // This worker's private buffers: allocated once by the worker itself (so the pages are
    // first touched by, and placed near, the core that uses them) and kept for later frames.
    static thread_local std::unique_ptr<Scratch> owned;
    if (!owned) owned.reset(new Scratch);
    Scratch &scratch = *owned;

    // ==================== PHASE 1: FILTERS, ONE TILE AT A TIME ====================
    // Static schedule: worker k takes a contiguous run of tile numbers (row-major), so its
    // tiles are neighbours. Tiles write disjoint label rectangles: no locks.
#pragma omp for schedule(static)
    for (int i = 0; i < tiles_across * tiles_down; ++i) {
      const int x = 1 + (i % tiles_across) * TILE_COLS;
      const int y = 1 + (i / tiles_across) * TILE_ROWS;
      const int width = std::min(TILE_COLS, w - 1 - x), height = std::min(TILE_ROWS, h - 1 - y);
      filter_tile(image, labels, w, h, x, y, width, height, low, high, scratch);
    }
    // (implicit barrier) Every label now exists. One worker clears the outer border.
#pragma omp master
    {
      std::fill_n(labels, w, 0);
      std::fill_n(labels + size_t(h - 1) * w, w, 0);
      for (int yy = 1; yy < h - 1; ++yy) labels[size_t(yy) * w] = labels[size_t(yy) * w + w - 1] = 0;
      filter_ms = (omp_get_wtime() - start) * 1000;
    }
#pragma omp barrier   // master has no implicit barrier

    // ==================== PHASE 2: HYSTERESIS PER SLAB ====================
    // Dynamic schedule: a worker that finishes an easy slab takes the next one.
    static thread_local std::vector<size_t> workspace;
#pragma omp for schedule(dynamic, 1)
    for (int s = 0; s < slabs; ++s) {
      const int first = slab_begin(s, slabs, h), end = slab_begin(s + 1, slabs, h);
      hysteresis_slab(w, end - first, labels + size_t(first) * w, edges + size_t(first) * w, workspace);
    }

    // ==================== PHASE 3: JOIN PATHS ACROSS SLAB SEAMS ====================
    // Round: every slab reads the (now stable) edge rows next to its two seams and collects weak
    // pixels that touch an edge on the other side, then floods from them inside its own slab.
    // Repeat until a round finds nothing (a path may cross several seams, or come back).
    while (slabs > 1) {
#pragma omp single
      active = 0;
#pragma omp for reduction(| : active) schedule(static)
      for (int s = 0; s < slabs; ++s) {
        std::vector<size_t> &seeds = seams[s];
        seeds.clear();
        const int first = slab_begin(s, slabs, h), end = slab_begin(s + 1, slabs, h);
        for (int side = 0; side < 2; ++side) {
          const int yy = side ? end - 1 : first, other = yy + (side ? 1 : -1);
          if (other < 0 || other >= h) continue;
          hysteresis_collect_seams(w, labels + size_t(yy) * w, edges + size_t(yy) * w,
                                   edges + size_t(other) * w, size_t(yy) * w, seeds);
        }
        active |= !seeds.empty();
      }
      if (!active) break;   // every worker sees the same reduced value
#pragma omp for schedule(dynamic, 1)
      for (int s = 0; s < slabs; ++s) {
        std::vector<size_t> &seeds = seams[s];
        const int first = slab_begin(s, slabs, h), end = slab_begin(s + 1, slabs, h);
        for (size_t p : seeds) edges[p] = 255;
        for (size_t k = 0; k < seeds.size(); ++k) {   // breadth-first, stays inside this slab
          const size_t p = seeds[k];
          const int yy = int(p / w);
          for (int dy = std::max(-1, first - yy); dy <= std::min(1, end - 1 - yy); ++dy)
            for (int dx = -1; dx <= 1; ++dx) {
              const size_t n = p + std::ptrdiff_t(dy) * w + dx;
              if (labels[n] == 1 && !edges[n]) { edges[n] = 255; seeds.push_back(n); }
            }
        }
      }
    }
  }
  track_ms = (omp_get_wtime() - start) * 1000 - filter_ms;
}
