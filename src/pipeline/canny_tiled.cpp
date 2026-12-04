#include "canny_tiled.hpp"
#include "../kernels/sobel/kernel_sobel.hpp"
#include "../kernels/gaussian/gaussian_avg.hpp"
#include "../kernels/nms/kernel_nms.hpp"
#include "../kernels/hysteresis/hysteresis_kernel.hpp"
#include <algorithm>
#include <cstring>
#include <immintrin.h>
#include <omp.h>
#include <vector>
#include <stdexcept>

// How the stages connect and what sizes they use: see canny_tiled.hpp.
namespace {
constexpr int TILE_ROWS = 64;                  // label rows per tile
constexpr int PASS_ROWS = SOBEL_ROWS - 2;      // label rows per Sobel + NMS pass (8)
constexpr int BLUR_ROWS = TILE_ROWS + 4;       // blurred rows one tile can need (68)
constexpr int PREFETCH_ROWS = PASS_ROWS;       // fetch image rows one pass ahead
static_assert(GAUSS_AVG_OUT_STRIDE == SOBEL_IN_STRIDE && (SOBEL_ROWS + 2) % 4 == 0 && PASS_ROWS % 4 == 0);
constexpr int PAD_STRIDE = 448;               // vpavgb Gaussian: one padded edge-tile input row
static_assert(PASS_ROWS == 8);

// Per-worker buffers, reused for every tile the worker runs.
struct Scratch {
    // Sobel input for the whole tile: row j is blurred image row (tile_y - 2 + j). Pass p hands
    // Sobel the 12 rows starting at row 8p, so rows shared by two passes are never copied.
    alignas(64) uint16_t blur[BLUR_ROWS * SOBEL_IN_STRIDE]{};
    alignas(64) int16_t gradient[3 * SOBEL_PLANE]{};   // M, Gx, Gy for SOBEL_ROWS rows
    // Temporary labels for partial tiles on the right and bottom edges.
    alignas(64) uint8_t labels[PASS_ROWS * SOBEL_MAX_WIDTH]{};
    // vpavgb Gaussian, edge tiles only: input rows with the columns outside the image reflected in.
    alignas(64) uint8_t pad[(SOBEL_ROWS + 6) * PAD_STRIDE]{};
};

/// Map a Gaussian input row to a valid row by mirroring at the image border.
/// For an image of height h, row -1 maps to 1 and row h maps to h - 2.
int reflect(int y, int h) {
    int period = 2 * (h - 1);
    int t = y % period;
    if (t < 0) t += period;
    return std::min(t, period - t);
}

/// Ask the CPU to bring the next pass's input bytes into cache early.
/// Gaussian calls this with the start and length of a readable row segment.
void prefetch(const uint8_t *p, int bytes) {
    for (int c = 0; c < bytes; c += 64) _mm_prefetch(reinterpret_cast<const char*>(p + c), _MM_HINT_T0);
    _mm_prefetch(reinterpret_cast<const char*>(p + bytes - 1), _MM_HINT_T0);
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
}  // namespace

/// Turn one grayscale image into a label image and a final binary edge image.
/// Supply separate input, label and edge buffers, each w * h bytes (w and h at least 5).
/// strip is the tile width. Workers filter tiles, then track edges across horizontal strips.
/// filter_ms measures through label-border clearing. track_ms measures the remaining time.
void canny_avg_tiled(const uint8_t *image, uint8_t *labels, uint8_t *edges, int w, int h,
                 int low, int high, int strip, double &filter_ms, double &track_ms) {
    if (w < 5 || h < 5 || strip < 64 || strip > 320 || strip % 64 ||
        low < 0 || high <= low || high > 32767) throw std::invalid_argument("Canny dimensions or thresholds");
    double begin = omp_get_wtime();
    int workers = std::min(h, omp_get_max_threads());
    // Short slabs reduce imbalance on photos with nonuniform edge density.
    const int slabs = workers == 1 ? 1 : std::min(workers * 2, std::max(1, h / 32));
    std::vector<std::vector<size_t>> seams(slabs);
    int active = 0;
    // Leave a one-pixel frame around the output.
    const int tiles_across = (w - 3) / strip + 1;
    const int tiles_down = (h - 3) / TILE_ROWS + 1;
    // One OpenMP team runs both phases. Each worker reuses its own scratch across tiles.
#pragma omp parallel num_threads(workers)
    {
        static thread_local Scratch scratch;

        // Static scheduling gives each worker a contiguous range of tile IDs.
        // Interior writes are disjoint, so neighboring tiles need no lock.
#pragma omp for schedule(static)
        for (int i = 0; i < tiles_across * tiles_down; ++i) {
            int tile_col = i % tiles_across;
            int tile_row = i / tiles_across;
            const int x = 1 + tile_col * strip;
            const int y = 1 + tile_row * TILE_ROWS;
            int width = std::min(strip, w - 1 - x), height = std::min(TILE_ROWS, h - 1 - y);
            filter_tile(image, labels, w, h, x, y, width, height, low, high, scratch);
        }
        // The tile loop ends with a barrier. One worker now clears the outer border.
#pragma omp master
        {
            std::fill_n(labels, w, 0);
            std::fill_n(labels + size_t(h - 1) * w, w, 0);
            for (int y = 1; y < h - 1; ++y) {
                uint8_t *row = labels + size_t(y) * w;
                row[0] = 0;
                row[w - 1] = 0;
            }
            filter_ms = (omp_get_wtime() - begin) * 1000;
        }
        // Master has no implicit barrier: finish the border before any slab reads it.
#pragma omp barrier

        static thread_local std::vector<size_t> queue;
        // Edge density varies by slab. Dynamic scheduling lets a free worker take the next slab.
#pragma omp for schedule(dynamic, 1)
        for (int s = 0; s < slabs; ++s) {
            int first = int(int64_t(s) * h / slabs), end = int(int64_t(s + 1) * h / slabs);
            hysteresis_slab(w, end-first, labels + size_t(first)*w, edges + size_t(first)*w, queue);
        }
        // All workers read stable seam rows, then flood only inside their own slab.
        // Repeat when a path crosses another boundary, including a return crossing.
        while (slabs > 1) {
            // Reset once per round. OR across slabs tells every worker whether another flood is needed.
#pragma omp single
            active = 0;
#pragma omp for reduction(|:active) schedule(static)
            for (int s = 0; s < slabs; ++s) {
                auto &seeds = seams[s];
                seeds.clear();
                int first = int(int64_t(s)*h/slabs), end = int(int64_t(s+1)*h/slabs);
                for (int side = 0; side < 2; ++side) {
                    int y = side ? end-1 : first, other = y + (side ? 1 : -1);
                    if (other < 0 || other >= h) continue;
                    hysteresis_collect_seams(w, labels + size_t(y)*w, edges + size_t(y)*w,
                                              edges + size_t(other)*w, size_t(y)*w, seeds);
                }
                active |= !seeds.empty();
            }
            if (!active) break;
#pragma omp for schedule(dynamic, 1)
            for (int s = 0; s < slabs; ++s) {
                auto &seeds = seams[s];
                int first = int(int64_t(s)*h/slabs), end = int(int64_t(s+1)*h/slabs);
                for (size_t p : seeds) edges[p] = 255;
                for (size_t k = 0; k < seeds.size(); ++k) {
                    size_t p = seeds[k];
                    int y = int(p / w);
                    for (int dy = std::max(-1, first-y); dy <= std::min(1, end-1-y); ++dy)
                        for (int dx = -1; dx <= 1; ++dx) {
                            size_t neighbor = p + std::ptrdiff_t(dy) * w + dx;
                            if (labels[neighbor] == 1 && !edges[neighbor]) {
                                edges[neighbor] = 255;
                                seeds.push_back(neighbor);
                            }
                        }
                }
            }
        }
    }
    track_ms = (omp_get_wtime() - begin) * 1000 - filter_ms;
}
