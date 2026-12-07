#pragma once

#include <cstdint>

// Filter 64 x 320 label tiles in eight-row passes, then track edges in slabs.
// Each pass uses 12 blurred rows and 10 gradient rows. Four blurred rows are reused.
// The three buffers are separate arrays of w * h bytes. Labels use 0/1/2; edges use
// 0/255. Dimensions are at least 5 and thresholds obey 0 <= low < high <= 32767.
// The output times report the filter phase and the tracking phase in milliseconds.
void canny_tiled(const uint8_t *image, uint8_t *labels, uint8_t *edges, int w, int h,
                 int low, int high, double &filter_ms, double &track_ms);
