#include "canny_tiled.hpp"
#include "../kernels/sobel/kernel_sobel.hpp"
#include "../kernels/gaussian/gaussian_avg.hpp"
#include "../kernels/nms/kernel_nms.hpp"
#include "../kernels/nms/detail/nms_impl.hpp"
#include "../kernels/hysteresis/hysteresis_kernel.hpp"
#include <algorithm>
#include <cstring>
#include <immintrin.h>
#include <omp.h>
#include <vector>
#include <memory>
#include <cstdlib>
#include <cstdio>
#include <stdexcept>

// How the stages connect and what sizes they use: see canny_tiled.hpp.
namespace {
constexpr int TILE_ROWS = 64;                  // label rows per tile
constexpr int PASS_ROWS = SOBEL_ROWS - 2;      // label rows per Sobel + NMS pass (8)
constexpr int BLUR_ROWS = TILE_ROWS + 4;       // blurred rows one tile can need (68)
constexpr int PREFETCH_ROWS = PASS_ROWS;       // fetch image rows one pass ahead
static_assert(GAUSS_AVG_OUT_STRIDE == SOBEL_IN_STRIDE && (SOBEL_ROWS + 2) % 4 == 0 && PASS_ROWS % 4 == 0);
constexpr int PAD_STRIDE = 448;               // vpavgb Gaussian: one padded edge-tile input row
static_assert(PASS_ROWS > 0 && PASS_ROWS % 2 == 0 && TILE_ROWS % PASS_ROWS == 0);

// Per-worker buffers, reused for every tile the worker runs.
struct Scratch {
    std::unique_ptr<GaussianWork, decltype(&gaussian_work_destroy)> gaussian;  // expand row + ring
    // Sobel input for the whole tile: row j is blurred image row (tile_y - 2 + j). Pass p hands
    // Sobel the 12 rows starting at row 8p, so rows shared by two passes are never copied.
    alignas(64) uint16_t blur[BLUR_ROWS * SOBEL_IN_STRIDE]{};
    alignas(64) int16_t gradient[3 * SOBEL_PLANE]{};   // M, Gx, Gy for SOBEL_ROWS rows
    // One label row per interior Sobel row. NMS and both thresholds fill this before the strip is reused.
    alignas(64) uint8_t labels[PASS_ROWS * SOBEL_MAX_WIDTH]{};
    // vpavgb Gaussian, edge tiles only: input rows with the columns outside the image reflected in.
    alignas(64) uint8_t pad[(SOBEL_ROWS + 6) * PAD_STRIDE]{};
    explicit Scratch(int width)
        : gaussian(gaussian_work_create(width + 64), gaussian_work_destroy) {}
};

Scratch &worker_scratch(int width) {
    static thread_local std::unique_ptr<Scratch> storage;
    static thread_local int capacity = 0;
    if (width > capacity) {
        storage = std::make_unique<Scratch>(width);
        capacity = width;
    }
    return *storage;
}

int reflect(int y, int h) {
    int period = 2 * (h - 1);
    int t = y % period;
    if (t < 0) t += period;
    return std::min(t, period - t);
}

unsigned long long morton_key(unsigned x, unsigned y) {
    unsigned long long key = 0;
    for (int i=0; x || y; ++i, x>>=1, y>>=1)
        key |= (static_cast<unsigned long long>((x&1) | ((y&1)<<1)) << (2*i));
    return key;
}

// Asks the cache for `bytes` bytes starting at p, one request per 64-byte line.
void prefetch(const uint8_t *p, int bytes) {
    for (int c = 0; c < bytes; c += 64) _mm_prefetch(reinterpret_cast<const char*>(p + c), _MM_HINT_T0);
    _mm_prefetch(reinterpret_cast<const char*>(p + bytes - 1), _MM_HINT_T0);
}

// One tile: label rows [y, y + height), columns [x, x + width) of `out`.
// staged = false: Gaussian runs here, from `image`. staged = true: `image` is already blurred.
template<bool staged, bool profile = false>
void tile(const uint8_t *image, uint8_t *out, int w, int h, int x, int y,
          int width, int height, GaussQ15 q, int low, int high, Scratch &s, double *times = nullptr) {
    // ==================== COLUMNS ====================
    const int nms_cols = (width + 63) / 64 * 64;                // NMS works in 64-column steps
    const int sobel_cols = (nms_cols + 2 + 31) / 32 * 32;       // + NMS halo, in 32-column steps
    const int input_cols = sobel_cols + 2;                      // + Sobel halo
    const int left = std::max(0, x - 4), right = std::min(w, x + sobel_cols + 2);
    const int gauss_cols = std::min(w - left, (right - left + 15) / 16 * 16);                        // + Gaussian halo, inside the image
    // Sobel input column i is image column x - 2 + i, i.e. Gaussian column offset + i.
    // Columns outside the image repeat the edge pixel: [begin, end) are real, the rest are filled.
    const int offset = x - 2 - left;
    const int begin = std::max(0, -offset), end = std::min(input_cols, gauss_cols - offset);

    // ==================== GAUSSIAN RING ====================
    // Ring row i holds the horizontal filter of image row reflect(first + i).
    GaussianWork *work = s.gaussian.get();
    const int first = std::clamp(y - 2, 0, h - 1) - 2;
    int latest = -1;                                            // last ring row computed
    [[maybe_unused]] auto image_row = [&](int i) { return image + size_t(reflect(first + i, h)) * w + left; };
    if constexpr (!staged)
        for (int i = 0; i < PREFETCH_ROWS; ++i) prefetch(image_row(i), gauss_cols);

    // Fills Sobel input row j with blurred image row (y - 2 + j), clamped to the image.
    auto blurred_row = [&](int j) {
        const int row = std::clamp(y - 2 + j, 0, h - 1);
        uint16_t *dst = s.blur + j * SOBEL_IN_STRIDE;
        if constexpr (staged) {
            const uint8_t *src = image + size_t(row) * w + (left + offset + begin);
            for (int i = begin; i < end; ++i) dst[i] = src[i - begin];
        } else {
            // Advance the ring to image row (row + 2), prefetching one pass ahead as it goes.
            const int last = row + 2 - first;
            while (latest < last) {
                ++latest;
                int16_t *expanded = gaussian_scratch(work);
                gaussian_expand_row(image_row(latest), expanded, gauss_cols);
                gaussian_horiz_row(expanded, gaussian_ring_row(work, latest % 5), gauss_cols, q);
                prefetch(image_row(latest + PREFETCH_ROWS), gauss_cols);
            }
            // Vertical filter of rows (row - 2 .. row + 2), written straight into Sobel's input.
            const int16_t *rows[5];
            for (int i = 0; i < 5; ++i)
                rows[i] = gaussian_ring_row(work, (last - 4 + i) % 5) + offset + begin;
            gaussian_vert_row_u16(rows, dst + begin, end - begin, q);
        }
        std::fill(dst, dst + begin, dst[begin]);
        std::fill(dst + end, dst + input_cols, dst[end - 1]);
    };
#ifndef GAUSS_Q15
    // ==================== VPAVGB GAUSSIAN: BLURRED ROWS [j0, j0 + n) IN ONE CALL ====================
    // Blurred row j is image row (y - 2 + j); its 5x5 window needs image rows (y - 4 + j) .. (y + j).
    // Kernel column 0 is image column x - 4, so output column i is image column x - 2 + i (Sobel's input).
    const int avg_cols = (input_cols + 31) / 32 * 32;
    const bool inside = x - 4 >= 0 && x + avg_cols <= w;       // no column of the window leaves the image
    [[maybe_unused]] auto blur_rows = [&](int j0, int n) {
        const uint8_t *rows[SOBEL_ROWS + 6];
        for (int i = 0; i < n + 4; ++i) {
            const uint8_t *src = image + size_t(reflect(y - 4 + j0 + i, h)) * w;
            if (inside) { rows[i] = src + (x - 4); continue; }
            // Edge tile: copy the columns inside the image, mirror the few outside (column -c -> c, w-1+c -> w-1-c).
            uint8_t *p = s.pad + i * PAD_STRIDE;
            const int c0 = x - 4, lo = std::max(0, c0), hi = std::min(w, c0 + avg_cols + 4);
            std::memcpy(p + (lo - c0), src + lo, hi - lo);
            for (int c = c0; c < lo; ++c) p[c - c0] = src[-c];
            for (int c = hi; c < c0 + avg_cols + 4; ++c) p[c - c0] = src[std::max(0, 2 * (w - 1) - c)];
            rows[i] = p;
        }
        for (int i = n + 4; i < n + 4 + PREFETCH_ROWS; ++i)     // next pass's image rows
            prefetch(image + size_t(reflect(y - 4 + j0 + i, h)) * w + std::max(0, x - 4), std::min(w, avg_cols + 4));
        gaussian_avg_kernel(rows, n, s.blur + j0 * SOBEL_IN_STRIDE, avg_cols);
        // Same borders as the Q15 path: rows above/below the image repeat the first/last blurred row,
        // columns left/right of the image repeat the edge pixel.
        const int col_begin = std::max(0, 2 - x), col_end = std::min(input_cols, w - x + 2);
        for (int j = j0; j < j0 + n; ++j) {
            uint16_t *dst = s.blur + j * SOBEL_IN_STRIDE;
            const int row = y - 2 + j;
            if (row < 0 || row >= h)
                std::memcpy(dst, s.blur + (std::clamp(row, 0, h - 1) - (y - 2)) * SOBEL_IN_STRIDE, input_cols * sizeof(uint16_t));
            std::fill(dst, dst + col_begin, dst[col_begin]);
            std::fill(dst + col_end, dst + input_cols, dst[col_end - 1]);
        }
    };
#endif
    auto new_rows = [&](int j0, int n) {
#ifndef GAUSS_Q15
        if constexpr (!staged) { blur_rows(j0, n); return; }
#endif
        for (int j = j0; j < j0 + n; ++j) blurred_row(j);
    };

    // ==================== PASSES: 12 BLURRED -> 10 GRADIENT -> 8 LABEL ROWS ====================
    double start = 0;
    if constexpr (profile) start = omp_get_wtime();
    for (int r = 0; r < height; r += PASS_ROWS) {
        // First pass: all 12 rows. Later passes: the 8 new rows (4 are shared with the pass before).
        if (r == 0) new_rows(0, SOBEL_ROWS + 2); else new_rows(r + 4, PASS_ROWS);
        if constexpr (profile) { double now=omp_get_wtime(); times[0]+=now-start; start=now; }
        sobel_kernel(s.blur + r * SOBEL_IN_STRIDE, s.gradient, sobel_cols);
        // Gradient row 0 is the halo above the first label; label column 0 is Sobel column 1.
        // Classify every interior row in one pass: NMS and both thresholds write 0/1/2.
        if constexpr (profile) { double now=omp_get_wtime(); times[1]+=now-start; start=now; }
        const int16_t *top = s.gradient + 1;
        const int16_t *gx = top + SOBEL_OUT_STRIDE + SOBEL_PLANE;
        const int n = std::min(PASS_ROWS, height - r);
        const bool direct = width == nms_cols && n == PASS_ROWS;
        auto *dest = direct ? out + size_t(y + r) * w + x : s.labels;
        const int stride = direct ? w : nms_cols;
        if constexpr (PASS_ROWS == 8)
            nms_labels_eight_rows(top, SOBEL_OUT_STRIDE, gx, gx + SOBEL_PLANE, SOBEL_OUT_STRIDE,
                                  dest, stride, nms_cols, low, high);
        else
            nms_labels_rows<PASS_ROWS>(top, SOBEL_OUT_STRIDE, gx, gx + SOBEL_PLANE, SOBEL_OUT_STRIDE,
                                       dest, stride, nms_cols, low, high);
        if (!direct)
            for (int k = 0; k < n; ++k)
                std::memcpy(out + size_t(y + r + k) * w + x, dest + size_t(k) * stride, width);
        if constexpr (profile) { double now=omp_get_wtime(); times[2]+=now-start; start=now; }
    }
}
}  // namespace

// Caller supplies disjoint buffers and dimensions >= 5. Outer NMS border is zero.
void canny_tiled(const uint8_t *image, uint8_t *labels, uint8_t *edges, int w, int h,
                 GaussQ15 q, int low, int high, int strip, double &filter_ms, double &track_ms,
                 FusionMode mode, bool mask_seeds) {
    if (w < 5 || h < 5 || strip < 64 || strip > 320 || strip % 64 ||
        low < 0 || high <= low || high > 32767) throw std::invalid_argument("Canny dimensions or thresholds");
    double begin = omp_get_wtime();
    int workers = std::min(h, omp_get_max_threads());
    // Short slabs reduce imbalance on photos with nonuniform edge density.
    const int slabs = workers == 1 ? 1 : std::min(workers * 2, std::max(1, h / 32));
    std::vector<std::vector<size_t>> seams(slabs);
    int active = 0;
    const bool profile = mode == FusionMode::row && std::getenv("CANNY_STAGE_TIMES");
    double stage_seconds[3]{};

    // Tiles cover label rows/columns 1 .. h-2 / w-2 (the outer border stays 0).
    const int nx = (w - 3) / strip + 1, ny = (h - 3) / TILE_ROWS + 1;
    struct Tile { unsigned long long key; int x, y; };
    std::vector<Tile> order;
    if (mode == FusionMode::morton) {
        for (int y = 0; y < ny; ++y) for (int x = 0; x < nx; ++x)
            order.push_back({morton_key(x, y), x, y});
        std::sort(order.begin(), order.end(), [](auto a, auto b) { return a.key < b.key; });
    }
    // Staged mode only: the whole blurred image, and the horizontal Gaussian rows it is made from.
    const int pitch = (w + 31) / 32 * 32;
    std::vector<uint8_t> full_blur;
    std::vector<int16_t> horizontal;
    int16_t *aligned = nullptr;
    if (mode == FusionMode::staged) {
        full_blur.resize(size_t(w) * h);
        horizontal.resize(size_t(pitch) * h + 16);
        aligned = horizontal.data() + ((32 - reinterpret_cast<uintptr_t>(horizontal.data()) % 32) % 32) / 2;
    }

#pragma omp parallel num_threads(workers)
    {
        double times[3]{};
        Scratch &scratch = worker_scratch(mode == FusionMode::staged ? w : strip);

        // ==================== STAGED ONLY: BLUR THE WHOLE IMAGE ====================
        if (mode == FusionMode::staged) {
#ifndef GAUSS_Q15
            // Comparison mode only: the vpavgb blur of the whole image, scalar, by one worker.
#pragma omp single
            gaussian_avg_ref(w, h, image, full_blur.data());
            (void)aligned;
#else
            auto *row = gaussian_scratch(scratch.gaussian.get());
#pragma omp for schedule(static)
            for (int y = 0; y < h; ++y) {
                gaussian_expand_row(image + size_t(y) * w, row, w);
                gaussian_horiz_row(row, aligned + size_t(y) * pitch, w, q);
            }
#pragma omp for schedule(static)
            for (int y = 0; y < h; ++y) {
                const int16_t *rows[5];
                for (int j = 0; j < 5; ++j) rows[j] = aligned + size_t(reflect(y + j - 2, h)) * pitch;
                gaussian_vert_row(rows, full_blur.data() + size_t(y) * w, w, q);
            }
#endif
        }

        // ==================== FILTERS: ONE TILE AT A TIME ====================
#pragma omp for schedule(static)
        for (int i = 0; i < nx * ny; ++i) {
            int x = 1 + (order.empty() ? i % nx : order[i].x) * strip;
            int y = 1 + (order.empty() ? i / nx : order[i].y) * TILE_ROWS;
            int width = std::min(strip, w - 1 - x), height = std::min(TILE_ROWS, h - 1 - y);
            if (mode == FusionMode::staged)
                tile<true>(full_blur.data(), labels, w, h, x, y, width, height, q, low, high, scratch);
            else if (profile)
                tile<false,true>(image, labels, w, h, x, y, width, height, q, low, high, scratch, times);
            else
                tile<false>(image, labels, w, h, x, y, width, height, q, low, high, scratch);
        }
        if (profile) for (int i=0;i<3;++i) {
#pragma omp atomic update
            stage_seconds[i] += times[i];
        }
#pragma omp master
        {
            std::fill_n(labels, w, 0);
            std::fill_n(labels + size_t(h - 1) * w, w, 0);
            for (int y = 1; y < h - 1; ++y) labels[size_t(y) * w] = labels[size_t(y + 1) * w - 1] = 0;
            filter_ms = (omp_get_wtime() - begin) * 1000;
        }
#pragma omp barrier

        static thread_local std::vector<size_t> queue;
        auto track = mask_seeds ? hysteresis_slab : hysteresis_kernel;
#pragma omp for schedule(dynamic, 1)
        for (int s = 0; s < slabs; ++s) {
            int first = int(int64_t(s) * h / slabs), end = int(int64_t(s + 1) * h / slabs);
            track(w, end-first, labels + size_t(first)*w, edges + size_t(first)*w, queue);
        }
        // All workers read stable seam rows, then flood only inside their own slab.
        // Repeat when a path crosses another boundary, including a return crossing.
        while (slabs > 1) {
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
                            size_t q = p + std::ptrdiff_t(dy)*w+dx;
                            if (labels[q]==1 && !edges[q]) { edges[q]=255; seeds.push_back(q); }
                        }
                }
            }
        }
    }
    track_ms = (omp_get_wtime() - begin) * 1000 - filter_ms;
    if (profile) std::printf("worker_ms gaussian=%.3f sobel=%.3f nms=%.3f\n", 1000*stage_seconds[0],1000*stage_seconds[1],1000*stage_seconds[2]);
}

void canny_slab_labels(const uint8_t *input, uint8_t *labels, int w, int padded_height,
                       int first_owned, int owned_rows, GaussQ15 q, int low, int high) {
    constexpr int strip = 320;
    const int begin = std::max(first_owned, 1);
    const int end = std::min(first_owned + owned_rows, padded_height - 1);
    std::fill_n(labels, size_t(w) * padded_height, 0);
#pragma omp parallel
    {
        Scratch &scratch = worker_scratch(strip);
#pragma omp for collapse(2) schedule(static)
        for (int y = begin; y < end; y += TILE_ROWS)
            for (int x = 1; x < w - 1; x += strip)
                tile<false>(input, labels, w, padded_height, x, y, std::min(strip, w - 1 - x),
                            std::min(TILE_ROWS, end - y), q, low, high, scratch);
    }
}
