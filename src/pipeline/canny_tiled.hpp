#pragma once
// =====================================================================================
// The fused, tiled, parallel Canny pipeline.
//
// Phase 1 - filters (OpenMP static schedule over tiles):
//   The image is cut into tiles of 64 label rows x 320 label columns. One worker runs all three
//   filter stages on its tile and keeps every intermediate row in its own small buffers, so the
//   intermediate images never go to memory. A tile is done in 8 passes of 8 label rows:
//
//       Gaussian  12 blurred rows   (5-row ring of horizontal rows -> vertical pass)
//         -> Sobel  10 rows of M, Gx, Gy   (1 halo row above and below for NMS)
//           -> NMS + double threshold  8 label rows, written straight into the label image
//
//   Working backwards: NMS compares each pixel with its neighbours, so 8 label rows need 10
//   gradient rows; Sobel is 3x3, so 10 gradient rows need 12 blurred rows. The next pass moves
//   down 8 rows; the bottom 4 blurred rows are already there, so only 8 new ones are blurred.
//   Columns the same way: 320 labels (5 x 64 NMS steps) -> 322 gradient columns, rounded up to
//   352 (11 x 32 Sobel steps) -> 354 blurred columns -> 358 image columns for the Gaussian.
//
// Phase 2 - hysteresis (OpenMP dynamic schedule over horizontal slabs, 2 per worker):
//   each worker tracks edges inside its slab, then seam rounds join paths that cross slab
//   borders, until no slab changes.
// =====================================================================================
#include <cstdint>

// image, labels and edges are separate w*h buffers (w, h >= 5). labels receives the NMS labels
// (0/1/2), edges the final edge map (0/255). 0 <= low < high <= 32767. filter_ms / track_ms
// return the time of phase 1 and phase 2.
void canny_tiled(const uint8_t *image, uint8_t *labels, uint8_t *edges, int w, int h,
                 int low, int high, double &filter_ms, double &track_ms);
