#pragma once
#include "../kernels/gaussian/gaussian_kernel.hpp"

// Each OpenMP worker filters its own tiles (up to 320 columns by 64 label rows).
// In the default AVG build, Gaussian uses rounded byte averages over a 5x5 window.
// It writes blurred pixels directly into the worker's 16-bit Sobel input buffer.
//
// One full-width production pass:
//   Gaussian supplies 12 blurred rows -> Sobel produces 10 gradient rows
//                                     -> NMS + threshold writes 8 label rows.
// Slide down 8 rows, retain the last 4 blurred rows and compute the next 8.
// Across the tile, 320 label columns need 322 gradient columns including neighbors.
// Sobel rounds up to 352 (groups of 32), requiring 354 blurred columns.
// AVG computes these in 32-column groups, with padding at image edges.
//
// Once all tiles finish, workers track edges in horizontal strips and propagate
// connections across strip boundaries. GAUSS_Q15 selects the weighted comparison build.

// Active AVG pipeline used by make fusion.
void canny_avg_tiled(const uint8_t *image, uint8_t *labels, uint8_t *edges, int w, int h,
                     int low, int high, int strip, double &filter_ms, double &track_ms);

// Comparison entry points are implemented in canny_tiled_old.cpp.
// row: tiles in row-major order (production). morton: tiles in Z order.
// staged: blur the whole image first, then run Sobel + NMS per tile (the partly fused version).
enum class FusionMode { row, morton, staged };

// Distinct contiguous image buffers. Writes NMS labels and the final edge image.
// Dimensions >= 5, strip a multiple of 64 in [64, 320], 0 <= low < high <= 32767.
void canny_tiled(const uint8_t *image, uint8_t *labels, uint8_t *edges, int w, int h,
                 GaussQ15 q, int low, int high, int strip, double &filter_ms, double &track_ms,
                 FusionMode mode = FusionMode::row, bool mask_seeds = false);

// Filters a slab padded with four real image rows at each internal MPI boundary.
void canny_slab_labels(const uint8_t *input, uint8_t *labels, int w, int padded_height,
                       int first_owned, int owned_rows, GaussQ15 q, int low, int high);
