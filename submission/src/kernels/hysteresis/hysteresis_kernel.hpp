#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

// =====================================================================================
// Stage 4: hysteresis (edge tracking). labels (0 rejected, 1 weak, 2 strong) -> edges (0/255).
//
// Rule: a strong pixel is an edge; a weak pixel is an edge if a path of 8-connected weak
// pixels joins it to a strong pixel. Same result as hysteresis() in src/reference.
//
// Method (one slab of rows, one thread):
//   1. Pack: 64 labels -> two 64-bit masks (weak = label == 1, reached = label == 2), 1 bit per
//      pixel, with AVX2 vpcmpeqb + vpmovmskb (32 pixels per instruction pair).
//   2. Sweep: reached |= weak AND (reached shifted left/right, and the rows above/below).
//      Sweeps alternate down and up so a path is followed in either direction.
//      On sparse photos only 64-pixel words that contain a weak pixel are visited.
//   3. After at most 16 sweeps, any path still growing is finished by a queue (BFS), which
//      is linear in the number of remaining pixels.
//   4. Unpack: bits -> 255 / 0 bytes with vpshufb + vpand + vpcmpeqb (32 pixels at a time).
//
// AVX2 only, like every other stage. One 64-bit word update handles 64 pixels, so the sweeps
// are scalar 64-bit integer code: a 64-pixel "vector" in a general-purpose register.
// =====================================================================================

// Track edges inside one slab of h rows. The first and last label of every row must be 0
// (the pipeline clears the image border). queue is reusable per-thread workspace.
void hysteresis_slab(int w, int h, const uint8_t *labels, uint8_t *edges, std::vector<size_t> &queue);

// Seam step between two slabs: append the absolute index of every weak, not-yet-edge pixel on
// this row (row_labels / row_edges) that touches an edge in the neighbouring row (other_edges)
// at column x-1, x or x+1. Row pointers start at column 0.
void hysteresis_collect_seams(int w, const uint8_t *row_labels, const uint8_t *row_edges,
                              const uint8_t *other_edges, size_t row_base, std::vector<size_t> &seeds);
