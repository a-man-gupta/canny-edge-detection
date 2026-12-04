#include "gaussian_avg.hpp"
#include <immintrin.h>
#include <vector>

// Binomial blur from byte averages (contract in gaussian_avg.hpp).
//
// Horizontal: H = t3(t3(a,b,c), t3(b,c,d), t3(c,d,e)) on five overlapping loads of one row.
// Vertical:   Y(k) = t3(H(k-1), H(k), H(k+1)),  out(k) = t3(Y(k-1), Y(k), Y(k+1)).
//             H and Y of the two rows above stay in registers, so the vertical pass costs
//             4 vpavgb per output row and no loads.
//
// The row loop is unrolled by hand, four output rows per iteration. The window (top, mid, new) lives
// in three registers per stage whose roles rotate from one step to the next, so sliding the window
// down needs no register copies inside the four steps (two per stage at the end of the iteration).
#define LOAD(p)        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p))
#define STORE(p, v)    _mm256_storeu_si256(reinterpret_cast<__m256i*>(p), (v))
#define AVG(a, b)      _mm256_avg_epu8((a), (b))
#define T3(l, c, r)    AVG(AVG((l), (r)), (c))

// 32 horizontal results of the row at p (p points at the leftmost of the five taps).
static inline __m256i horizontal(const uint8_t* p) {
    __m256i a = LOAD(p), b = LOAD(p + 1), c = LOAD(p + 2), d = LOAD(p + 3), e = LOAD(p + 4);
    return T3(T3(a, b, c), T3(b, c, d), T3(c, d, e));
}

// 32 blurred bytes -> 32 uint16 values for Sobel.
static inline void store_u16(uint16_t* o, __m256i v) {
    STORE(o,      _mm256_cvtepu8_epi16(_mm256_castsi256_si128(v)));
    STORE(o + 16, _mm256_cvtepu8_epi16(_mm256_extracti128_si256(v, 1)));
}

// One output row: new input row k (pointer p) enters the window, blurred row goes to o.
#define STEP(p, o, h_top, h_mid, h_new, y_top, y_mid, y_new) do { \
    h_new = horizontal(p);                         \
    y_new = T3(h_top, h_mid, h_new);               \
    store_u16(o, T3(y_top, y_mid, y_new));         \
} while (0)

void gaussian_avg_kernel(const uint8_t* const* rows, int out_rows, uint16_t* out, int width) {
    constexpr int S = GAUSS_AVG_OUT_STRIDE;
    for (int x = 0; x < width; x += 32) {
        // ==================== SETUP: INPUT ROWS 0..3 ====================
        __m256i h0 = horizontal(rows[0] + x), h1 = horizontal(rows[1] + x);
        __m256i h2 = horizontal(rows[2] + x), h3 = horizontal(rows[3] + x);
        __m256i y0 = T3(h0, h1, h2);               // Y(1)
        __m256i y1 = T3(h1, h2, h3);               // Y(2)
        h0 = h2; h1 = h3;                          // window: H(2), H(3)
        __m256i h2n, y2;

        // ==================== FOUR OUTPUT ROWS PER ITERATION ====================
        const uint8_t* const* in = rows + 4;
        uint16_t* o = out + x;
        for (int r = 0; r < out_rows; r += 4, in += 4, o += 4 * S) {
            STEP(in[0] + x, o,         h0, h1, h2n, y0, y1, y2);    // window (h1, h2n)
            STEP(in[1] + x, o + S,     h1, h2n, h0, y1, y2, y0);    // window (h2n, h0)
            STEP(in[2] + x, o + 2 * S, h2n, h0, h1, y2, y0, y1);    // window (h0, h1)
            STEP(in[3] + x, o + 3 * S, h0, h1, h2n, y0, y1, y2);    // window (h1, h2n)
            h0 = h1; h1 = h2n;                                      // back to (h0, h1)
            y0 = y1; y1 = y2;
        }
    }
}

#undef STEP
#undef T3
#undef AVG
#undef STORE
#undef LOAD

// ---- scalar reference ----------------------------------------------------------------------------
static inline int avg1(int a, int b) { return (a + b + 1) >> 1; }
static inline int t3(int l, int c, int r) { return avg1(avg1(l, r), c); }
static inline int mirror(int p, int n) { return p < 0 ? -p : (p >= n ? 2 * n - 2 - p : p); }

void gaussian_avg_ref(int w, int h, const uint8_t* in, uint8_t* out) {
    std::vector<uint8_t> hz(size_t(w) * h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            auto p = [&](int dx) { return int(in[size_t(y) * w + mirror(x + dx, w)]); };
            hz[size_t(y) * w + x] = uint8_t(t3(t3(p(-2), p(-1), p(0)), t3(p(-1), p(0), p(1)), t3(p(0), p(1), p(2))));
        }
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            auto q = [&](int dy) { return int(hz[size_t(mirror(y + dy, h)) * w + x]); };
            out[size_t(y) * w + x] = uint8_t(t3(t3(q(-2), q(-1), q(0)), t3(q(-1), q(0), q(1)), t3(q(0), q(1), q(2))));
        }
}
