// Experiment: does removing split loads help? Same vpavgb kernel, but each row is read with two ALIGNED
// loads and the x-1..x+2 neighbours are built with vperm2i128 + vpalignr (port 5) instead of three
// overlapping unaligned loads that straddle cache lines. Compared against gaussian_avg_kernel on the same
// data (outputs must match), core cycles per pass from perf.
#include "../kernels/gaussian/gaussian_avg.hpp"
#include "../common/perf_counter.hpp"
#include <immintrin.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

#define LOAD(p)      _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p))
#define LOADA(p)     _mm256_load_si256(reinterpret_cast<const __m256i*>(p))
#define STORE(p, v)  _mm256_storeu_si256(reinterpret_cast<__m256i*>(p), (v))
#define AVG(a, b)    _mm256_avg_epu8((a), (b))
#define T3(l, c, r)  AVG(AVG((l), (r)), (c))

// p is 32-byte aligned; taps at p+0..p+4 for 32 outputs.
static inline __m256i horizontal_aligned(const uint8_t* p) {
    __m256i A = LOADA(p), B = LOADA(p + 32);
    __m256i X = _mm256_permute2x128_si256(A, B, 0x21);            // [A.hi | B.lo]
    __m256i b = _mm256_alignr_epi8(X, A, 1), c = _mm256_alignr_epi8(X, A, 2);
    __m256i d = _mm256_alignr_epi8(X, A, 3), e = _mm256_alignr_epi8(X, A, 4);
    return T3(T3(A, b, c), T3(b, c, d), T3(c, d, e));
}
static inline void store_u16(uint16_t* o, __m256i v) {
    STORE(o,      _mm256_cvtepu8_epi16(_mm256_castsi256_si128(v)));
    STORE(o + 16, _mm256_cvtepu8_epi16(_mm256_extracti128_si256(v, 1)));
}
#define STEP(p, o, ht, hm, hn, yt, ym, yn) do { hn = horizontal_aligned(p); yn = T3(ht, hm, hn); \
    store_u16(o, T3(yt, ym, yn)); } while (0)

__attribute__((noinline)) void kernel_aligned(const uint8_t* const* rows, int out_rows, uint16_t* out, int width) {
    constexpr int S = GAUSS_AVG_OUT_STRIDE;
    for (int x = 0; x < width; x += 32) {
        __m256i h0 = horizontal_aligned(rows[0] + x), h1 = horizontal_aligned(rows[1] + x);
        __m256i h2 = horizontal_aligned(rows[2] + x), h3 = horizontal_aligned(rows[3] + x);
        __m256i y0 = T3(h0, h1, h2), y1 = T3(h1, h2, h3);
        h0 = h2; h1 = h3;
        __m256i h2n, y2;
        const uint8_t* const* in = rows + 4;
        uint16_t* o = out + x;
        for (int r = 0; r < out_rows; r += 4, in += 4, o += 4 * S) {
            STEP(in[0] + x, o,         h0, h1, h2n, y0, y1, y2);
            STEP(in[1] + x, o + S,     h1, h2n, h0, y1, y2, y0);
            STEP(in[2] + x, o + 2 * S, h2n, h0, h1, y2, y0, y1);
            STEP(in[3] + x, o + 3 * S, h0, h1, h2n, y0, y1, y2);
            h0 = h1; h1 = h2n; y0 = y1; y1 = y2;
        }
    }
}

int main() {
    constexpr int ROWS = 8, COLS = 384, S = GAUSS_AVG_OUT_STRIDE, CALLS = 100000, TRIALS = 9;
    alignas(64) static uint8_t img[ROWS + 4][512];
    alignas(64) static uint16_t out_a[ROWS * S], out_b[ROWS * S];
    for (int r = 0; r < ROWS + 4; ++r) for (int c = 0; c < 512; ++c) img[r][c] = uint8_t((r * 37 + c * 11 + (c * c >> 3)) & 255);
    const uint8_t* rows[ROWS + 4];
    for (int r = 0; r < ROWS + 4; ++r) rows[r] = img[r];
    gaussian_avg_kernel(rows, ROWS, out_a, COLS);
    kernel_aligned(rows, ROWS, out_b, COLS);
    for (int r = 0; r < ROWS; ++r)
        if (std::memcmp(out_a + r * S, out_b + r * S, COLS * 2)) { std::printf("MISMATCH row %d\n", r); return 1; }
    std::printf("outputs identical\n");
    PerfCounter pc;
    auto time = [&](const char* name, auto f) {
        for (int i = 0; i < CALLS / 10; ++i) f();
        std::vector<double> c;
        for (int t = 0; t < TRIALS; ++t) {
            auto a = pc.read_now();
            for (int i = 0; i < CALLS; ++i) f();
            auto b = pc.read_now();
            c.push_back(PerfDelta(a, b).cycles / CALLS);
        }
        std::sort(c.begin(), c.end());
        std::printf("%-28s cycles/pass median %.1f (min %.1f)  %.1f%% of 64 ops/cycle\n", name, c[TRIALS / 2], c[0],
                    100.0 * 1584 * 32 / c[TRIALS / 2] / 64);
    };
    for (int k = 0; k < 2; ++k) {
        time("unaligned loads (current)", [&] { gaussian_avg_kernel(rows, ROWS, out_a, COLS); });
        time("aligned + vpalignr", [&] { kernel_aligned(rows, ROWS, out_b, COLS); });
    }
}
