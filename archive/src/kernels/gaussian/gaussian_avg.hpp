#pragma once

#include <cstdint>

// 5x5 binomial blur [1 4 6 4 1]/16 (about sigma = 1), AVX2 bytes, built only from vpavgb.
//
//   avg(a, b)    = (a + b + 1) >> 1                       one vpavgb, 32 pixels
//   t3(l, c, r)  = avg(avg(l, r), c)                      ~ (l + 2c + r) / 4
//   5-tap        = t3(t3(a,b,c), t3(b,c,d), t3(c,d,e))   ~ (a + 4b + 6c + 4d + e) / 16
//
// Same layout as the Sobel kernel: walk down one 32-column group at a time, keep the vertical
// window in registers and slide it one row per output row.
//
//   rows[i]   input row i, pointing at the input column of output column -2 (2 bytes of halo left,
//             readable up to width + 2 on the right). out_rows + 4 rows are read.
//   out       out_rows rows of `width` uint16 values in [0, 255], GAUSS_AVG_OUT_STRIDE elements apart
//             (Sobel's input type and row stride, so Sobel is unchanged).
//   out_rows  multiple of 4 (the row loop is unrolled by four).
//   width     multiple of 32.
//
// Output row r is the blur centred on input row r + 2. Rounding: every vpavgb rounds up, so the
// result is about +1 grey level above the exact binomial; Sobel only takes differences, so a uniform
// bias cancels there.
constexpr int GAUSS_AVG_OUT_STRIDE = 480;   // = SOBEL_IN_STRIDE; fixed so the four stores use constant offsets
void gaussian_avg_kernel(const uint8_t* const* rows, int out_rows, uint16_t* out, int width);

// Plain scalar reference of the same filter on a whole image (w, h >= 3): identical rounding, and the
// image edges reflected without repeating the edge pixel (like gaussian_ref_q). Bit-exact with the kernel.
void gaussian_avg_ref(int w, int h, const uint8_t* in, uint8_t* out);
