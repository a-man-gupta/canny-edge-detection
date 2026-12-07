#pragma once
// =====================================================================================
// Baseline: plain scalar C++ Canny with exactly the same integer math as the fast pipeline.
//
// This is (a) the correctness oracle - every timed frame of the pipeline must match its labels
// and edges byte for byte - and (b) the baseline in the performance plots. It is compiled with
// -O3 and auto-vectorization OFF, so it measures one scalar instruction stream per pixel.
//
//   1. Gaussian   5x5 separable, Q15 weights, the same rounding as gaussian_kernel.hpp
//   2. Sobel      Gx, Gy, M = |Gx| + |Gy| (int16), image edge pixels are repeated
//   3. NMS        direction from Gx, Gy with tan 22.5 = 27146 / 65536, keep if
//                 M > first neighbour and M >= second neighbour
//   4. Threshold  label = (M > low) + (M > high) for kept pixels, border pixels = 0
//   5. Hysteresis breadth-first search from every strong pixel through weak pixels
// =====================================================================================
#include "../kernels/gaussian/gaussian_kernel.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace reference {

// Mirror index without repeating the edge sample: -1 -> 1, n -> n - 2.
inline int reflect1(int p, int n) { return p < 0 ? -p : (p >= n ? 2 * n - 2 - p : p); }
inline int mulq(int a, int c) { return (a * c + 16384) >> 15; }   // = vpmulhrsw

// 1. Gaussian, same contract as the AVX2 kernel.
inline void gaussian(int w, int h, const uint8_t *in, uint8_t *out, const GaussQ15 &q) {
  std::vector<int> horizontal(size_t(w) * h);
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < w; ++x) {
      auto X = [&](int dx) { return int(in[size_t(y) * w + reflect1(x + dx, w)]) << 6; };
      horizontal[size_t(y) * w + x] = mulq(X(0), q.c0) + mulq(X(-1) + X(1), q.c1) + mulq(X(-2) + X(2), q.c2);
    }
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < w; ++x) {
      auto H = [&](int dy) { return horizontal[size_t(reflect1(y + dy, h)) * w + x]; };
      const int v = (mulq(H(0), q.c0) + mulq(H(-1) + H(1), q.c1) + mulq(H(-2) + H(2), q.c2) + 32) >> 6;
      out[size_t(y) * w + x] = uint8_t(std::clamp(v, 0, 255));
    }
}

// 5. Hysteresis: grow from strong pixels through 8-connected weak pixels.
inline void hysteresis(const std::vector<uint8_t> &labels, int w, int h, std::vector<uint8_t> &edges,
                       std::vector<size_t> &queue) {
  queue.clear();
  std::fill(edges.begin(), edges.end(), 0);
  for (size_t i = 0; i < labels.size(); ++i)
    if (labels[i] == 2) { edges[i] = 255; queue.push_back(i); }
  for (size_t head = 0; head < queue.size(); ++head) {
    const size_t i = queue[head];
    const int y = int(i / w), x = int(i % w);
    for (int dy = -1; dy <= 1; ++dy)
      for (int dx = -1; dx <= 1; ++dx) {
        if (y + dy < 0 || y + dy >= h || x + dx < 0 || x + dx >= w) continue;
        const size_t n = size_t(y + dy) * w + x + dx;
        if (labels[n] == 1 && !edges[n]) { edges[n] = 255; queue.push_back(n); }
      }
  }
}

// The whole baseline. labels and edges must have w * h elements.
inline void canny(const std::vector<uint8_t> &src, std::vector<uint8_t> &labels, std::vector<uint8_t> &edges,
                  int w, int h, const GaussQ15 &q, int low, int high) {
  std::vector<uint8_t> blur(src.size());
  gaussian(w, h, src.data(), blur.data(), q);

  // 2. Sobel (edge pixels repeated, as the pipeline's Sobel input does).
  std::vector<int16_t> mag(src.size()), gx(src.size()), gy(src.size());
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < w; ++x) {
      auto P = [&](int dy, int dx) {
        return int(blur[size_t(std::clamp(y + dy, 0, h - 1)) * w + std::clamp(x + dx, 0, w - 1)]);
      };
      const size_t p = size_t(y) * w + x;
      gx[p] = int16_t(P(-1, 1) - P(-1, -1) + 2 * (P(0, 1) - P(0, -1)) + P(1, 1) - P(1, -1));
      gy[p] = int16_t(P(1, -1) + 2 * P(1, 0) + P(1, 1) - P(-1, -1) - 2 * P(-1, 0) - P(-1, 1));
      mag[p] = int16_t(std::abs(gx[p]) + std::abs(gy[p]));
    }

  // 3 + 4. NMS and double threshold (one-pixel border stays 0).
  std::fill(labels.begin(), labels.end(), 0);
  for (int y = 1; y < h - 1; ++y)
    for (int x = 1; x < w - 1; ++x) {
      const size_t p = size_t(y) * w + x;
      const int ax = std::abs(gx[p]), ay = std::abs(gy[p]), t = ax * 27146 / 65536;
      int first = -1, second = 1;                                       // horizontal
      if (ay > t + 2 * ax) { first = -w; second = w; }                  // vertical
      else if (ay > t) { first = -w + ((gx[p] < 0) != (gy[p] < 0) ? 1 : -1); second = -first; }  // diagonal
      if (mag[p] > mag[p + first] && mag[p] >= mag[p + second]) labels[p] = uint8_t((mag[p] > low) + (mag[p] > high));
    }

  // 5. Hysteresis.
  std::vector<size_t> queue;
  hysteresis(labels, w, h, edges, queue);
}

}  // namespace reference
