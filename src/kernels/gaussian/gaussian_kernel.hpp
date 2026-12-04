#pragma once
// =====================================================================================
// Stage 1: 5x5 Gaussian blur (sigma = 1), separable, AVX2, int16 fixed point.
//
// The 5x5 filter is split into two 5-tap passes that use the same weights:
//
//   horizontal  H(x) = M(X(x), c0) + M(X(x-1) + X(x+1), c1) + M(X(x-2) + X(x+2), c2)
//   vertical    Y(y) = M(H(y), c0) + M(H(y-1) + H(y+1), c1) + M(H(y-2) + H(y+2), c2)
//   output      blur = clamp((Y + 32) >> 6, 0, 255)
//
// where
//   X = pixel << 6                 the pixel in "Q6" (6 fraction bits), 0 .. 16320
//   M(a, c) = (a * c + 16384) >> 15   a rounded multiply by c / 32768 (one vpmulhrsw)
//   c0, c1, c2                     the Q15 weights of the 1-D Gaussian (13193, 8002, 1785 for
//                                  sigma = 1), with c0 + 2 c1 + 2 c2 = 32767
//
// Pairs of mirrored neighbours are added BEFORE the multiply (the filter is symmetric), so each
// pass costs 2 pair adds + 3 multiplies + 2 sum adds = 7 vector instructions per 16 pixels.
// A pair sum is at most 2 * 255 * 64 = 32640 < 32768, so it never overflows int16.
//
// How the tiled pipeline uses it (see src/pipeline/canny_tiled.cpp), one image row at a time:
//   1. gaussian_expand_row   uint8 image row  -> Q6 int16 "temp" row (+2 reflected samples a side)
//   2. gaussian_horiz_row    temp row         -> one horizontal row, stored in a 5-row ring
//   3. gaussian_vert_row_u16 5 ring rows      -> one blurred row, written straight into the
//                                                uint16 buffer that Sobel reads
// Moving down one output row needs one new image row: the other four ring rows are reused.
//
// SIMD layout: one ymm register = 16 int16 values = 16 neighbouring columns.
//   Horizontal: the neighbours x-2 .. x+2 are loaded with five overlapping loads that start one
//               column apart (p-2, p-1, p, p+1, p+2). Lane i of each load is then the right
//               neighbour for output i, so no shuffle is needed (loads have 2 ports, the shuffle
//               unit has 1).
//   Vertical:   the five rows are five pointers; lane i of every row is the same column.
// =====================================================================================
#include <cstddef>
#include <cstdint>

// Q15 weights of the 1-D 5-tap Gaussian.
struct GaussQ15 {
  int16_t c0, c1, c2;   // centre, +-1, +-2
};

// Weights for the given sigma, rounded so that c0 + 2*c1 + 2*c2 = 32767 exactly.
GaussQ15 gaussian_q15(float sigma);

// Per-thread workspace: the temp (expanded) row and the 5-row ring of horizontal results.
// Both are 4096-byte aligned. Not thread-safe: create one per OpenMP worker.
struct GaussianWork;
GaussianWork* gaussian_work_create(int max_width);
void gaussian_work_destroy(GaussianWork* work);
int16_t* gaussian_scratch(GaussianWork* work);              // temp row, points at sample 0
int16_t* gaussian_ring_row(GaussianWork* work, int slot);   // ring slot 0..4

// uint8 row of w pixels -> Q6 int16 row. Writes samples -2 .. w+1: the two samples beyond each
// end are mirror images (sample -1 = sample 1, sample w = sample w-2), like the scalar reference.
void gaussian_expand_row(const uint8_t* in, int16_t* scratch, int w);

// Horizontal pass over ceil(w/16) vectors of 16 outputs. Reads scratch[-2 .. 16*ceil(w/16)+1].
void gaussian_horiz_row(const int16_t* scratch, int16_t* hrow, int w, const GaussQ15& q);

// Vertical pass + rounding: rows[0..4] are the horizontal rows y-2 .. y+2. Writes w values
// (rounded up to a multiple of 16) as uint16 in [0, 255], the type Sobel reads.
void gaussian_vert_row_u16(const int16_t* const rows[5], uint16_t* out, int w, const GaussQ15& q);
