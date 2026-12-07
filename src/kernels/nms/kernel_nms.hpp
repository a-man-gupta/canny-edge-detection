#pragma once
#include <cstddef>
#include <cstdint>

// =====================================================================================
// Stage 3: non-maximum suppression (NMS) fused with the double threshold. AVX2, int16.
//
// Input: Sobel's three int16 planes, M = |Gx| + |Gy| <= 2040, Gx, Gy.
// Output: one uint8 label per pixel: 0 = rejected, 1 = weak edge, 2 = strong edge.
//
// Per pixel:
//   1. Direction from Gx, Gy (no division, no atan, no branches). With t = 0.414 |Gx|:
//        horizontal  if |Gy| <= t
//        vertical    if |Gy| >  t + 2|Gx|      (0.414 + 2 = 2.414 = tan 67.5 deg)
//        diagonal    otherwise; the sign of Gx*Gy picks which diagonal.
//      t is one vpmulhuw: (|Gx| * 27146) >> 16, and 27146 / 65536 = 0.4142 = tan 22.5 deg.
//   2. Keep test against the two neighbours n1, n2 along the direction:
//        c > n1 AND c >= n2   <=>   c > max(n1, n2 - 1)      (exact for integers)
//      so every direction is ONE threshold, and all four thresholds are computed up front
//      (they do not depend on the direction). Three blends pick the right one.
//   3. Double threshold in the same register: label = (c > max(limit, low)) ? 1 + (c > high) : 0.
//
// Layout:
//   top     magnitude row ABOVE the first output row, at output column 0. Rows top-1 ..
//           top+rows+1 are read, and one column on each side.
//   gx, gy  first output row, column 0.          Strides are in int16 elements.
//   out     first label row, column 0, stride os bytes.
//   width   a positive multiple of 64; 0 <= low < high <= 32767.
// Loop: one step = 64 columns (4 groups of 16 lanes) x 2 rows = 8 independent groups.
//       Two groups pack into one 32-byte label store.
// =====================================================================================

// 8 label rows: what one pipeline pass needs (10 Sobel rows = 8 interior rows + 2 halo).
void nms_labels_eight_rows(const int16_t *top, std::ptrdiff_t ms, const int16_t *gx, const int16_t *gy,
                           std::ptrdiff_t gs, uint8_t *out, std::ptrdiff_t os, int width, int low, int high);

// 10 label rows: used by the L1 benchmark (matches a 10-row Sobel tile).
void nms_labels_ten_rows(const int16_t *top, std::ptrdiff_t ms, const int16_t *gx, const int16_t *gy,
                         std::ptrdiff_t gs, uint8_t *out, std::ptrdiff_t os, int width, int low, int high);
