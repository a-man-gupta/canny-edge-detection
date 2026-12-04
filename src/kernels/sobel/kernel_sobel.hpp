#pragma once
#include <cstdint>

// =====================================================================================
// Sobel 3x3, exact int16, L1 magnitude M = |Gx| + |Gy|.
//
//   Input   SOBEL_ROWS + 2 rows of blurred pixels, uint16 in [0, 255], row stride SOBEL_IN_STRIDE.
//           Column 0 is the pixel left of the first output; width + 2 columns are read.
//   Output  three int16 planes in one buffer, SOBEL_ROWS rows each, row stride SOBEL_OUT_STRIDE:
//             M  at output,  Gx at output + SOBEL_PLANE,  Gy at output + 2 * SOBEL_PLANE.
//           |Gx|, |Gy| <= 1020 and M <= 2040, so int16 is exact.
//   Width   a positive multiple of 32, at most SOBEL_MAX_WIDTH.
//   Loop    one iteration = SOBEL_ROWS rows x 32 columns (two independent groups of 16 lanes).
//
// SOBEL_ROWS = 10 in the pipeline: 8 label rows for NMS + 1 halo row above and below.
// Fixed strides let every load and store use a constant offset from one pointer.
//
// Row pitch 480 elements = 960 bytes = 15 cache lines. 15 shares no factor with the 64 L1
// sets, so consecutive rows start in sets 0, 15, 30, 45, 60, 11, ... and spread over all sets
// instead of piling into a few (a 512-element pitch = 16 lines would reuse only 4 start sets).
//
// Work per 16 columns (one group) and SOBEL_ROWS output rows:
//   per input row  (SOBEL_ROWS + 2 rows): 3 loads, D = R - L, T = R + C, 2T, S = 2T - D  (4 ALU)
//   per output row (SOBEL_ROWS rows):     E, Gx, Gy, |Gx|, |Gy|, M                      (6 ALU)
//   setup: one extra add                                                                  (1 ALU)
//   = 4 * 12 + 6 * 10 + 1 = 109 ALU instructions for 160 outputs.
// All of them can run on ports 0, 1, 5 except the 20 abs (ports 0, 1), so the peak is
// 3 ports x 16 lanes = 48 int16 operations per cycle.
// =====================================================================================
#ifndef SOBEL_ROWS
#define SOBEL_ROWS 10
#endif
constexpr int SOBEL_MAX_WIDTH = 384;
constexpr int SOBEL_IN_STRIDE = 480;   // uint16 elements per input row
constexpr int SOBEL_OUT_STRIDE = 480;  // int16 elements per output row
constexpr int SOBEL_PLANE = SOBEL_ROWS * SOBEL_OUT_STRIDE;

void sobel_kernel(const uint16_t *input, int16_t *output, int width);
