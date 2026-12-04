// Stage 3: fused NMS + double threshold. Math and layout: kernel_nms.hpp.
#include "kernel_nms.hpp"
#include <immintrin.h>

namespace {
// Helpers so the loop body reads like the math.
inline __m256i LOAD(const int16_t *p) { return _mm256_loadu_si256((const __m256i *)p); }
inline __m256i ADD(__m256i a, __m256i b) { return _mm256_add_epi16(a, b); }
inline __m256i SUB(__m256i a, __m256i b) { return _mm256_sub_epi16(a, b); }
inline __m256i ABS(__m256i a) { return _mm256_abs_epi16(a); }
inline __m256i MAX(__m256i a, __m256i b) { return _mm256_max_epi16(a, b); }
inline __m256i GT(__m256i a, __m256i b) { return _mm256_cmpgt_epi16(a, b); }   // -1 where a > b
inline __m256i AND(__m256i a, __m256i b) { return _mm256_and_si256(a, b); }
inline __m256i XOR(__m256i a, __m256i b) { return _mm256_xor_si256(a, b); }
inline __m256i MUL_HIGH(__m256i a, __m256i b) { return _mm256_mulhi_epu16(a, b); }   // (a*b) >> 16
inline __m256i SELECT(__m256i mask, __m256i yes, __m256i no) { return _mm256_blendv_epi8(no, yes, mask); }

// keep = c > first AND c >= second  <=>  c > max(first, second - 1). Both neighbours come
// straight from memory (each is used once), so they never occupy a register.
inline __m256i THRESHOLD(const int16_t *first, const int16_t *second, __m256i one) {
  return MAX(LOAD(first), SUB(LOAD(second), one));
}

// Work per 16 pixels (one group): 2 loads (Gx, Gy) + 8 neighbour loads + 1 centre load,
//   ALU: 2 abs, 1 multiply-high, 2 adds, 2 compares (direction), 1 xor + 1 shift (sign),
//        4 x (sub + max) thresholds, 3 blends, max + 2 compares + sub + and (labels)
//   plus, per two groups, 1 pack + 1 permute (port 5) and one 32-byte store.
// Longest chain: load -> abs -> mulhi (5 cycles) -> add -> compare -> 3 blends -> compare -> and,
// about 23 cycles. 8 independent groups per loop step (4 column groups x 2 rows) hide it.
template <int Rows>
void nms_labels_rows(const int16_t *top, std::ptrdiff_t ms, const int16_t *gx, const int16_t *gy,
                     std::ptrdiff_t gs, uint8_t *out, std::ptrdiff_t os, int width, int low, int high) {
  const __m256i one = _mm256_set1_epi16(1);
  const __m256i tan22 = _mm256_set1_epi16(27146);   // tan(22.5 deg) * 65536
  const __m256i lowv = _mm256_set1_epi16(static_cast<short>(low));
  const __m256i highv = _mm256_set1_epi16(static_cast<short>(high));
  for (int x = 0; x < width; x += 64) {
    // Unroll pairs of rows only: unrolling all 10 rows spilled registers and halved the speed.
#pragma GCC unroll 2
    for (int r = 0; r < Rows; ++r) {
#pragma GCC unroll 2
      for (int pair = 0; pair < 2; ++pair) {
        __m256i labels[2];
#pragma GCC unroll 2
        for (int j = 0; j < 2; ++j) {
          const int c0 = x + 32 * pair + 16 * j;
          const int16_t *up = top + r * ms + c0, *mid = up + ms, *down = mid + ms;

          // ==================== 1. DIRECTION ====================
          const __m256i dx = LOAD(gx + r * gs + c0), dy = LOAD(gy + r * gs + c0);
          const __m256i ax = ABS(dx), ay = ABS(dy);
          const __m256i t = MUL_HIGH(ax, tan22);                       // 0.414 |Gx|
          const __m256i not_h = GT(ay, t);                             // not horizontal
          const __m256i vert = GT(ay, ADD(t, ADD(ax, ax)));            // vertical
          const __m256i sign = _mm256_srai_epi16(XOR(dx, dy), 15);     // Gx, Gy have opposite signs

          // ==================== 2. ONE THRESHOLD PER DIRECTION ====================
          const __m256i t_h = THRESHOLD(mid - 1, mid + 1, one);        // left, right
          const __m256i t_v = THRESHOLD(up, down, one);                // top, bottom
          const __m256i t_d1 = THRESHOLD(up - 1, down + 1, one);       // top-left, bottom-right
          const __m256i t_d2 = THRESHOLD(up + 1, down - 1, one);       // top-right, bottom-left

          // ==================== 3. PICK ONE, COMPARE ONCE, LABEL ====================
          __m256i limit = SELECT(sign, t_d2, t_d1);
          limit = SELECT(not_h, limit, t_h);
          limit = SELECT(vert, t_v, limit);
          const __m256i c = LOAD(mid);
          // kept and above low -> -1 mask; 1 - (c > high) is 1 (weak) or 2 (strong).
          labels[j] = AND(GT(c, MAX(limit, lowv)), SUB(one, GT(c, highv)));
        }
        // Two groups of 16 words -> 32 bytes. packus works inside 128-bit lanes, so one
        // vpermq restores column order before the store.
        __m256i packed = _mm256_packus_epi16(labels[0], labels[1]);
        packed = _mm256_permute4x64_epi64(packed, 0xd8);
        _mm256_storeu_si256((__m256i *)(out + r * os + x + 32 * pair), packed);
      }
    }
  }
}
}  // namespace

void nms_labels_eight_rows(const int16_t *top, std::ptrdiff_t ms, const int16_t *gx, const int16_t *gy,
                           std::ptrdiff_t gs, uint8_t *out, std::ptrdiff_t os, int width, int low, int high) {
  nms_labels_rows<8>(top, ms, gx, gy, gs, out, os, width, low, high);
}

void nms_labels_ten_rows(const int16_t *top, std::ptrdiff_t ms, const int16_t *gx, const int16_t *gy,
                         std::ptrdiff_t gs, uint8_t *out, std::ptrdiff_t os, int width, int low, int high) {
  nms_labels_rows<10>(top, ms, gx, gy, gs, out, os, width, low, high);
}
