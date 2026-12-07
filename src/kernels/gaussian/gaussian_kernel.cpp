// Stage 1: 5x5 Gaussian blur, AVX2 int16 fixed point. Math and data layout: gaussian_kernel.hpp.
#include "gaussian_kernel.hpp"

#include <immintrin.h>

#include <cmath>
#include <cstdlib>
#include <cstring>

// Keeps a pointer opaque to the optimizer. Without it GCC rewrites the loops to use one shared
// index register ([base + index*2]); an indexed memory operand of a 3-operand AVX instruction is
// split into two micro-ops on Cascade Lake, which costs front-end bandwidth. With KEEP every
// stream keeps its own pointer and every load is a plain [pointer + constant].
#define KEEP(p) asm("" : "+r"(p))

// Small helpers so the kernels below read like the math in the header.
static inline __m256i LOAD(const int16_t* p) { return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p)); }
static inline __m256i ADD(__m256i a, __m256i b) { return _mm256_add_epi16(a, b); }
static inline __m256i MUL_Q15(__m256i a, __m256i c) { return _mm256_mulhrs_epi16(a, c); }   // (a*c + 16384) >> 15

// =====================================================================================
// One 5-tap pass for 16 neighbouring outputs. Both passes use it:
//   horizontal: the five pointers are the same row shifted by -2 .. +2 columns
//   vertical:   the five pointers are five rows at the same column
// Work per call: 5 loads, 2 pair adds, 3 multiplies, 2 sum adds.
// The three multiplies do not depend on each other, so they can overlap.
// =====================================================================================
static inline __m256i gaussian_5tap(const int16_t* outer_l, const int16_t* inner_l, const int16_t* middle,
                                    const int16_t* inner_r, const int16_t* outer_r,
                                    __m256i c0, __m256i c1, __m256i c2) {
  const __m256i center = LOAD(middle);
  const __m256i inner = ADD(LOAD(inner_l), LOAD(inner_r));   // x-1 + x+1   (same weight c1)
  const __m256i outer = ADD(LOAD(outer_l), LOAD(outer_r));   // x-2 + x+2   (same weight c2)
  const __m256i sum = ADD(MUL_Q15(center, c0), MUL_Q15(inner, c1));
  return ADD(sum, MUL_Q15(outer, c2));
}

// Horizontal: five overlapping loads from one row (the shifted-load trick, no shuffles).
#define HORIZONTAL(s) gaussian_5tap((s) - 2, (s) - 1, (s), (s) + 1, (s) + 2, c0, c1, c2)
// Vertical: the same column of the five ring rows.
#define VERTICAL(r, x) gaussian_5tap((r)[0] + (x), (r)[1] + (x), (r)[2] + (x), (r)[3] + (x), (r)[4] + (x), c0, c1, c2)

// =====================================================================================
// Setup: weights and workspace
// =====================================================================================
GaussQ15 gaussian_q15(float sigma) {
  double g[3], sum = 0;
  for (int k = -2; k <= 2; ++k) sum += std::exp(-(double)(k * k) / (2.0 * sigma * sigma));
  for (int k = 0; k <= 2; ++k) g[k] = std::exp(-(double)(k * k) / (2.0 * sigma * sigma)) / sum;
  GaussQ15 q;
  q.c1 = (int16_t)std::lround(g[1] * 32768.0);
  q.c2 = (int16_t)std::lround(g[2] * 32768.0);
  q.c0 = (int16_t)(32767 - 2 * q.c1 - 2 * q.c2);   // makes a flat image stay flat
  return q;
}

struct GaussianWork {
  size_t pitch;          // distance between ring rows, in int16 elements
  int16_t* scratch_mem;  // temp (expanded) row
  int16_t* ring_mem;     // four history rows plus a batch of new rows
};

static void* aligned_zero(size_t bytes) {
  void* p = nullptr;
  if (posix_memalign(&p, 4096, bytes)) abort();
  memset(p, 0, bytes);
  return p;
}

GaussianWork* gaussian_work_create(int max_width) {
  GaussianWork* k = new GaussianWork;
  const size_t rounded = ((size_t)max_width + 31) & ~(size_t)31;
  // Ring pitch: padded, and moved off multiples of 1024 bytes so that the same column of the
  // five ring rows does not land in the same L1 set (4K aliasing / set conflicts).
  k->pitch = rounded + 32;
  while ((k->pitch * 2) % 1024 == 0) k->pitch += 32;
  k->scratch_mem = (int16_t*)aligned_zero((rounded + 96) * sizeof(int16_t));
  k->ring_mem = (int16_t*)aligned_zero((4 + GAUSS_BATCH) * k->pitch * sizeof(int16_t));
  return k;
}

void gaussian_work_destroy(GaussianWork* k) {
  if (!k) return;
  free(k->scratch_mem);
  free(k->ring_mem);
  delete k;
}

// Sample 0 sits 64 bytes into the allocation, so samples -2 and -1 have room and sample 0 is
// 32-byte aligned (aligned vector stores in the expand loop).
int16_t* gaussian_scratch(GaussianWork* k) { return k->scratch_mem + 32; }
int16_t* gaussian_ring_row(GaussianWork* k, int slot) { return k->ring_mem + (size_t)slot * k->pitch; }

// =====================================================================================
// Phase 1 - expand: uint8 -> Q6 int16 (zero-extend, then shift left by 6).
// 64 pixels per iteration: 4 loads of 16 bytes, 4 vpmovzxbw, 4 vpsllw, 4 aligned stores.
// =====================================================================================
static inline __m256i widen_q6(__m128i bytes) { return _mm256_slli_epi16(_mm256_cvtepu8_epi16(bytes), 6); }

// The last partial vector is done out of line so the hot loop keeps a small stack frame.
__attribute__((noinline)) static void expand_tail(const uint8_t* in, int16_t* s, int rem) {
  uint8_t tmp[16] = {0};
  memcpy(tmp, in, (size_t)rem);
  _mm256_store_si256((__m256i*)s, widen_q6(_mm_loadu_si128((const __m128i*)tmp)));
}

void gaussian_expand_row(const uint8_t* in, int16_t* s, int w) {
  const uint8_t* src = in;
  int16_t* dst = s;
  int x = 0;
  for (; x + 64 <= w; x += 64) {
    const __m256i a = widen_q6(_mm_loadu_si128((const __m128i*)(src)));
    const __m256i b = widen_q6(_mm_loadu_si128((const __m128i*)(src + 16)));
    const __m256i c = widen_q6(_mm_loadu_si128((const __m128i*)(src + 32)));
    const __m256i d = widen_q6(_mm_loadu_si128((const __m128i*)(src + 48)));
    _mm256_store_si256((__m256i*)(dst), a);
    _mm256_store_si256((__m256i*)(dst + 16), b);
    _mm256_store_si256((__m256i*)(dst + 32), c);
    _mm256_store_si256((__m256i*)(dst + 48), d);
    src += 64; dst += 64;
    KEEP(src); KEEP(dst);
  }
  for (; x + 16 <= w; x += 16)
    _mm256_store_si256((__m256i*)(s + x), widen_q6(_mm_loadu_si128((const __m128i*)(in + x))));
  if (x < w) expand_tail(in + x, s + x, w - x);
  // Mirror two samples at each end (the edge sample itself is not repeated).
  s[-1] = s[1];     s[-2] = s[2];
  s[w] = s[w - 2];  s[w + 1] = s[w - 3];
}

// =====================================================================================
// Phase 2 - horizontal pass. 64 outputs per iteration = 4 independent groups of 16.
// Why 4 groups: vpmulhrsw has a 5-cycle latency and 2 can start per cycle, so 5 x 2 = 10
// multiplies must be in flight to keep both multiply ports busy. One group has 3 independent
// multiplies; 4 groups give 12 >= 10. More groups would need more than 16 ymm registers.
// =====================================================================================
void gaussian_horiz_row(const int16_t* s, int16_t* h, int w, const GaussQ15& q) {
  const __m256i c0 = _mm256_set1_epi16(q.c0), c1 = _mm256_set1_epi16(q.c1), c2 = _mm256_set1_epi16(q.c2);
  const int vectors = (w + 15) >> 4;
  const int16_t* src = s;
  int16_t* dst = h;
  int v = 0;
  for (; v + 4 <= vectors; v += 4) {
    const __m256i h0 = HORIZONTAL(src + 0);
    const __m256i h1 = HORIZONTAL(src + 16);
    const __m256i h2 = HORIZONTAL(src + 32);
    const __m256i h3 = HORIZONTAL(src + 48);
    _mm256_store_si256(reinterpret_cast<__m256i*>(dst + 0), h0);
    _mm256_store_si256(reinterpret_cast<__m256i*>(dst + 16), h1);
    _mm256_store_si256(reinterpret_cast<__m256i*>(dst + 32), h2);
    _mm256_store_si256(reinterpret_cast<__m256i*>(dst + 48), h3);
    src += 64; dst += 64;
    KEEP(src); KEEP(dst);
  }
  // 0 to 3 vectors are left over.
  for (; v < vectors; ++v, src += 16, dst += 16)
    _mm256_store_si256(reinterpret_cast<__m256i*>(dst), HORIZONTAL(src));
}

// =====================================================================================
// Phase 3 - vertical pass + rounding, written as uint16 for Sobel.
// Same 4-group structure as the horizontal pass (12 independent multiplies per iteration;
// measured 0.985 vs 1.04 cycles/pixel for one group per iteration).
// (Y + 32) >> 6 equals vpmulhrsw(Y, 512) for Y >= 0: one multiply instead of an add and a shift.
// min/max clamps to [0, 255] (needed only for rounding at the very top of the range).
// =====================================================================================
template<bool normalized>
static inline __m256i finish(__m256i y, __m256i k512, __m256i lo, __m256i hi) {
  const __m256i rounded = MUL_Q15(y, k512);
  // With normalized nonnegative weights each pass adds at most 1.5 Q6
  // units of rounding error. Even 255*64 + 3 rounds back to 255.
  if constexpr (normalized) return rounded;
  return _mm256_min_epi16(_mm256_max_epi16(rounded, lo), hi);
}

template<bool normalized>
static inline __attribute__((always_inline)) void vertical_row(const int16_t* const r[5], uint16_t* out, int w, const GaussQ15& q) {
  const __m256i c0 = _mm256_set1_epi16(q.c0), c1 = _mm256_set1_epi16(q.c1), c2 = _mm256_set1_epi16(q.c2);
  const __m256i k512 = _mm256_set1_epi16(512), lo = _mm256_setzero_si256(), hi = _mm256_set1_epi16(255);
  const int vectors = (w + 15) >> 4;
  int v = 0;
  for (; v + 4 <= vectors; v += 4) {
    const int x = 16 * v;
    const __m256i y0 = VERTICAL(r, x);
    const __m256i y1 = VERTICAL(r, x + 16);
    const __m256i y2 = VERTICAL(r, x + 32);
    const __m256i y3 = VERTICAL(r, x + 48);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + x), finish<normalized>(y0, k512, lo, hi));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + x + 16), finish<normalized>(y1, k512, lo, hi));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + x + 32), finish<normalized>(y2, k512, lo, hi));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + x + 48), finish<normalized>(y3, k512, lo, hi));
  }
  for (; v < vectors; ++v) {   // 0 to 3 vectors left
    const int x = 16 * v;
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + x), finish<normalized>(VERTICAL(r, x), k512, lo, hi));
  }
}

void gaussian_vert_row_u16(const int16_t* const r[5], uint16_t* out, int w, const GaussQ15& q) {
  vertical_row<false>(r, out, w, q);
}

void gaussian_vert_normalized_u16(const int16_t* const r[5], uint16_t* out, int w, const GaussQ15& q) {
  if (w == 354) vertical_row<true>(r, out, 354, q);
  else vertical_row<true>(r, out, w, q);
}

#undef HORIZONTAL
#undef VERTICAL
#undef KEEP

void gaussian_horizontal_crop(GaussianWork* work, const uint8_t* input, int width, int first, int count, int16_t* dst, const GaussQ15& q) {

  if (width == 368 && first == 2 && count == 354) {
    gaussian_expand_row(input, gaussian_scratch(work), 368);
    gaussian_horiz_row(gaussian_scratch(work) + 2, dst, 354, q);
    return;
  }
  int16_t* tmp = gaussian_scratch(work);
  gaussian_expand_row(input, tmp, width);
  gaussian_horiz_row(tmp + first, dst, count, q);
}

// The blur output and the horizontal row ring occupy separate allocations.
void gaussian_vertical_block(const int16_t* const* rows, uint16_t* __restrict__ dst, int stride, const GaussQ15& q) {
  const __m256i c0 = _mm256_set1_epi16(q.c0), c1 = _mm256_set1_epi16(q.c1), c2 = _mm256_set1_epi16(q.c2);
  const __m256i rounding = _mm256_set1_epi16(512);
  for (int x = 0; x < 368; x += 16) {
    __m256i a = LOAD(rows[0] + x), b = LOAD(rows[1] + x);
    __m256i c = LOAD(rows[2] + x), d = LOAD(rows[3] + x);
    #pragma GCC unroll 8
    for (int y = 0; y < GAUSS_BATCH; ++y) {
      const __m256i e = LOAD(rows[y+4] + x);
      const __m256i center = MUL_Q15(c, c0);
      const __m256i inner = MUL_Q15(ADD(b, d), c1);
      const __m256i outer = MUL_Q15(ADD(a, e), c2);
      const __m256i sum = ADD(ADD(outer, inner), center);
      _mm256_storeu_si256((__m256i*)(dst + y*stride + x), MUL_Q15(sum, rounding));
      a = b; b = c; c = d; d = e;
    }
  }
}

template<int Rows>
static void filter_band(const uint8_t* const* input, int16_t* __restrict__ history,
                        int16_t* __restrict__ expanded, uint16_t* __restrict__ dst, const GaussQ15& q) {
  constexpr int strip = GaussianBand::width, pitch = GaussianBand::pitch;
  constexpr int row_pitch = GaussianBand::history_pitch;
  const __m256i c0 = _mm256_set1_epi16(q.c0), c1 = _mm256_set1_epi16(q.c1);
  const __m256i c2 = _mm256_set1_epi16(q.c2), round = _mm256_set1_epi16(512);
  for (int left = 0; left < 368; left += strip) {
    const int width = 368 - left < strip ? 368 - left : strip;
    for (int r = 0; r < Rows; ++r) {
      int16_t* t = expanded + r * pitch;
      const uint8_t* src = input[r] + left;
      for (int x = 0; x < width; x += 16)
        _mm256_store_si256((__m256i*)(t + x), widen_q6(_mm_loadu_si128((const __m128i*)(src + x))));
      // Four overlapping samples bridge adjacent strips. On the last strip only padding uses them.
      if (left + width < 368) {
        uint32_t tail;
        memcpy(&tail, src + width, sizeof(tail));
        _mm_storel_epi64((__m128i*)(t + width), _mm256_castsi256_si128(widen_q6(_mm_cvtsi32_si128(tail))));
      }
    }
    for (int x = 0; x < width; x += 16) {
      int16_t* hrow = history + left + x;
      auto a = LOAD(hrow), b = LOAD(hrow + row_pitch);
      auto c = LOAD(hrow + 2 * row_pitch), d = LOAD(hrow + 3 * row_pitch);
      #pragma GCC unroll 12
      for (int r = 0; r < Rows; ++r) {
        const int16_t* t = expanded + r * pitch + x;
        const auto h = gaussian_5tap(t, t+1, t+2, t+3, t+4, c0, c1, c2);
        if (r >= Rows - 4)
          _mm256_store_si256((__m256i*)(hrow + (r - (Rows - 4)) * row_pitch), h);
        const auto inner = MUL_Q15(ADD(b, d), c1), outer = MUL_Q15(ADD(a, h), c2);
        const auto v = ADD(MUL_Q15(c, c0), ADD(inner, outer));
        _mm256_store_si256((__m256i*)(dst + r * 480 + left + x), MUL_Q15(v, round));
        a = b; b = c; c = d; d = h;
      }
    }
  }
}

void gaussian_band_rows(GaussianBand& band, const uint8_t* const* input, int rows,
                        uint16_t* dst, const GaussQ15& q) {
  if (rows == 12) filter_band<12>(input, band.history, band.expanded, dst, q);
  else if (rows == 8) filter_band<8>(input, band.history, band.expanded, dst, q);
  else abort();
}
