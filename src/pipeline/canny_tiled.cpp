// The fused, tiled, parallel Canny pipeline. Overview and sizes: canny_tiled.hpp.
#include "canny_tiled.hpp"
#include "../kernels/gaussian/gaussian_kernel.hpp"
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
static_assert(PASS_ROWS == 8 && TILE_ROWS % PASS_ROWS == 0, "a tile is a whole number of passes");
static_assert(TILE_COLS % 64 == 0 && (TILE_COLS + 2 + 31) / 32 * 32 <= SOBEL_MAX_WIDTH, "tile must fit the Sobel buffer");

// ==================== PER-WORKER BUFFERS ====================
// Allocated once per OpenMP worker (thread_local) and reused for every tile it runs, so no
// two cores ever write the same buffer.
//
//   gaussian  expanded input row + eight horizontal rows; each four-row batch reuses its four predecessors
//   blur      68 blurred rows x 480 uint16 (Sobel's input for the whole tile)       = 65,280 B
//             Pass p uses rows 8p .. 8p+11, so the 4 rows shared by two passes are never copied.
//   gradient  M, Gx, Gy planes, 10 rows x 480 int16 each                            = 28,800 B
//   labels    8 rows x 384 bytes, used only for partial tiles at the right/bottom edge
// What one Sobel step touches: 12 blurred rows x 12 lines + 30 gradient rows x 11 lines =
// 474 cache lines, below the 512 lines of L1. The 480-element pitch (15 lines) spreads the row
// starts over all 64 sets, so at most 9 lines want any one set.
struct Scratch {
  GaussianWork *gaussian = gaussian_work_create(TILE_COLS + 64);
  alignas(64) uint16_t blur[BLUR_ROWS * SOBEL_IN_STRIDE]{};
  alignas(64) int16_t gradient[3 * SOBEL_PLANE]{};
  alignas(64) uint8_t labels[PASS_ROWS * SOBEL_MAX_WIDTH]{};
  GaussianBand band;
  ~Scratch() { gaussian_work_destroy(gaussian); }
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

// =====================================================================================
// One tile: label rows [y, y + height) and columns [x, x + width) of `out`.
// =====================================================================================
void filter_tile(const uint8_t *image, uint8_t *out, int w, int h, int x, int y, int width, int height,
                 const GaussQ15 &q, int low, int high, Scratch &s) {
  // ==================== COLUMNS: work backwards from the labels ====================
  const int nms_cols = (width + 63) / 64 * 64;              // NMS runs in steps of 64 columns
  const int sobel_cols = (nms_cols + 2 + 31) / 32 * 32;     // + 1 neighbour each side, steps of 32
  const int input_cols = sobel_cols + 2;                    // + Sobel's 3x3 halo
  // Gaussian columns: image columns [left, left + gauss_cols), inside the image.
  const int left = std::max(0, x - 4);
  const int right = std::min(w, x + sobel_cols + 2);
  const int gauss_cols = std::min(w - left, (right - left + 15) / 16 * 16);
  // Sobel input column i is image column x - 2 + i = Gaussian column offset + i.
  // Columns [begin, end) are inside the image; the rest repeat the edge pixel.
  const int offset = x - 2 - left;
  const int begin = std::max(0, -offset), end = std::min(input_cols, gauss_cols - offset);

  // ==================== GAUSSIAN: HORIZONTAL ROW RING ====================
  // Ring row i holds the horizontal pass of image row reflect(first + i), in slot i % slots.
  GaussianWork *work = s.gaussian;
  const int first = std::clamp(y - 2, 0, h - 1) - 2;
  constexpr int slots = GAUSS_BATCH + 4;
  int latest = -1;   // newest ring row computed so far
  auto image_row = [&](int i) { return image + size_t(reflect(first + i, h)) * w + left; };
  for (int i = 0; i < PREFETCH_ROWS; ++i) prefetch(image_row(i), gauss_cols);

  // Blurred row j of the tile (image row y - 2 + j, clamped to the image) -> s.blur row j.
  auto blurred_row = [&](int j) {
    const int row = std::clamp(y - 2 + j, 0, h - 1);
    uint16_t *dst = s.blur + j * SOBEL_IN_STRIDE;
    // Bring the ring up to image row (row + 2): usually exactly one new image row.
    const int last = row + 2 - first;
    while (latest < last) {
      ++latest;
      gaussian_horizontal_crop(work, image_row(latest), gauss_cols, offset + begin, end - begin,
                               gaussian_ring_row(work, latest % slots), q);
      prefetch(image_row(latest + PREFETCH_ROWS), gauss_cols);
    }
    // Vertical pass over ring rows (row - 2 .. row + 2), written straight into Sobel's input.
    const int16_t *rows[5];
    for (int i = 0; i < 5; ++i) rows[i] = gaussian_ring_row(work, (last - 4 + i) % slots);
    gaussian_vert_normalized_u16(rows, dst + begin, end - begin, q);
    // Outside the image Sobel sees the nearest edge pixel.
    std::fill(dst, dst + begin, dst[begin]);
    std::fill(dst + end, dst + input_cols, dst[end - 1]);
  };

  // ==================== PASSES: 12 BLURRED -> 10 GRADIENT -> 8 LABEL ROWS ====================
  // Interior tiles consume consecutive image rows. Border tiles use the reflected-row path below.
  const int passes = (height + PASS_ROWS - 1) / PASS_ROWS;
  const bool use_band = gauss_cols == 368 && offset == 2 && input_cols == 354 &&
                        y >= 4 && y + passes * PASS_ROWS + 4 <= h && SOBEL_IN_STRIDE == 480;
  if (use_band) {
    for (int i = 0; i < 4; ++i)
      gaussian_horizontal_crop(work, image_row(i), 368, 2, 354,
                               s.band.history + i * GaussianBand::history_pitch, q);
    latest = 3;
  }
  for (int r = 0; r < height; r += PASS_ROWS) {
    // First pass: blur all 12 rows. Later passes: rows r+4 .. r+11 (rows r .. r+3 are reused).
    const int first_new = r == 0 ? 0 : r + 4;
    int j = first_new;
    const int limit = r + SOBEL_ROWS + 2;
    if (use_band) {
      const int count = limit - j, top = first + latest + 1;
      const uint8_t* src[12];
      const uint8_t* head = image + size_t(top) * w + left;
      for (int i = 0; i < count; ++i) src[i] = head + size_t(i) * w;
      if (top + count + PASS_ROWS <= h)
        for (int i = 0; i < PASS_ROWS; ++i) prefetch(head + size_t(count + i) * w, gauss_cols);
      gaussian_band_rows(s.band, src, count, s.blur + j * SOBEL_IN_STRIDE, q);
      latest += count;
      j = limit;
    }
    while (j < limit) {
      const int row = y - 2 + j;
      if (end - begin != 354 || begin != 0 || end != input_cols ||
          j + GAUSS_BATCH > limit || row < 0 || row + GAUSS_BATCH > h) {
        blurred_row(j++);
        continue;
      }
      const int last = row + GAUSS_BATCH - 1 + 2 - first;
      while (latest < last) {
        ++latest;
        gaussian_horizontal_crop(work, image_row(latest), gauss_cols, offset, input_cols,
                                 gaussian_ring_row(work, latest % slots), q);
        prefetch(image_row(latest + PREFETCH_ROWS), gauss_cols);
      }
      const int16_t* rows[slots];
      for (int k = 0; k < slots; ++k) rows[k] = gaussian_ring_row(work, (last - slots + 1 + k) % slots);
      gaussian_vertical_block(rows, s.blur + j * SOBEL_IN_STRIDE, SOBEL_IN_STRIDE, q);
      j += GAUSS_BATCH;
    }

    // Sobel: 12 blurred rows from row r -> 10 rows of M, Gx, Gy.
    sobel_kernel(s.blur + r * SOBEL_IN_STRIDE, s.gradient, sobel_cols);

    // NMS + threshold on the 8 interior rows. Gradient row 0 is the halo above the first label,
    // and label column 0 is Sobel column 1.
    const int16_t *magnitude = s.gradient + 1;
    const int16_t *gx = magnitude + SOBEL_OUT_STRIDE + SOBEL_PLANE;
    const int16_t *gy = gx + SOBEL_PLANE;
    const int label_rows = std::min(PASS_ROWS, height - r);
    // Full blocks write the label image directly. Partial blocks (right/bottom edge) go through
    // s.labels and only the valid pixels are copied out.
    const bool direct = width == nms_cols && label_rows == PASS_ROWS;
    uint8_t *dest = direct ? out + size_t(y + r) * w + x : s.labels;
    const int stride = direct ? w : nms_cols;
    nms_labels_eight_rows(magnitude, SOBEL_OUT_STRIDE, gx, gy, SOBEL_OUT_STRIDE, dest, stride, nms_cols, low, high);
    if (!direct)
      for (int k = 0; k < label_rows; ++k) std::memcpy(out + size_t(y + r + k) * w + x, dest + size_t(k) * stride, width);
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
  const GaussQ15 q = gaussian_q15(1.0f);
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
      filter_tile(image, labels, w, h, x, y, width, height, q, low, high, scratch);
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
