// Stage 4: hysteresis on a slab with 1-bit-per-pixel masks. Method: hysteresis_kernel.hpp.
#include "hysteresis_kernel.hpp"
#include <algorithm>
#include <cstring>
#include <immintrin.h>

// ==================== AVX2 byte <-> bit helpers ====================
// 32 labels -> 32-bit mask of the lanes equal to `value` (vpcmpeqb + vpmovmskb).
static inline uint32_t equal_mask(const uint8_t *p, __m256i value) {
  return uint32_t(_mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)p), value)));
}
// 64 labels -> 64-bit mask. A short last word (n < 64) is copied into a zero-padded buffer first.
static inline uint64_t equal_mask64(const uint8_t *p, int n, __m256i value) {
  alignas(32) uint8_t tmp[64];
  if (n < 64) { std::memset(tmp, 0, 64); std::memcpy(tmp, p, n); p = tmp; }
  return equal_mask(p, value) | uint64_t(equal_mask(p + 32, value)) << 32;
}
// 32 bits -> 32 bytes of 0xFF / 0x00. Broadcast the word, give byte k a copy of source byte k/8
// (vpshufb), then test bit k%8 of it with one AND + compare.
static inline __m256i bits_to_bytes(uint32_t bits) {
  const __m256i pick = _mm256_setr_epi8(0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1,
                                        2, 2, 2, 2, 2, 2, 2, 2, 3, 3, 3, 3, 3, 3, 3, 3);
  const __m256i bit = _mm256_set1_epi64x(0x8040201008040201LL);
  const __m256i spread = _mm256_shuffle_epi8(_mm256_set1_epi32(int(bits)), pick);
  return _mm256_cmpeq_epi8(_mm256_and_si256(spread, bit), bit);
}

// =====================================================================================
// Finish paths that were still growing after the bounded sweeps.
// Every unreached weak pixel that touches a reached pixel goes into a queue, and the queue
// then grows through weak labels exactly like the scalar reference.
// =====================================================================================
static void finish_frontier(int w, int h, const uint8_t *labels, uint8_t *out,
                            const uint64_t *reached, const uint64_t *weak, int pitch) {
  static thread_local std::vector<size_t> frontier;
  frontier.clear();
  const int words = (w - 1) / 64 + 1;
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < words; ++x) {
      const size_t i = size_t(y) * pitch + x;
      const uint64_t pending = weak[i] & ~reached[i];
      if (!pending) continue;
      uint64_t adjacent = 0;   // pixels next to a reached pixel (8 directions)
      for (int dy = std::max(-1, -y); dy <= std::min(1, h - 1 - y); ++dy) {
        const uint64_t *row = reached + size_t(y + dy) * pitch;
        adjacent |= row[x] | (row[x] << 1) | (row[x] >> 1);
        if (x) adjacent |= row[x - 1] >> 63;
        if (x + 1 < words) adjacent |= row[x + 1] << 63;
      }
      for (uint64_t bits = adjacent & pending; bits; bits &= bits - 1) {
        const size_t p = size_t(y) * w + x * 64 + __builtin_ctzll(bits);
        out[p] = 255;
        frontier.push_back(p);
      }
    }
  }
  for (size_t k = 0; k < frontier.size(); ++k) {
    const size_t p = frontier[k];
    const int y = int(p / w), x = int(p % w);
    for (int dy = std::max(-1, -y); dy <= std::min(1, h - 1 - y); ++dy)
      for (int dx = std::max(-1, -x); dx <= std::min(1, w - 1 - x); ++dx) {
        const size_t q = size_t(y + dy) * w + x + dx;
        if (labels[q] == 1 && !out[q]) { out[q] = 255; frontier.push_back(q); }
      }
  }
}

// Words (y, x) that contain at least one weak pixel: the only words a sweep must visit.
struct WeakWord { int y, x; };
static thread_local std::vector<WeakWord> weak_words;

// =====================================================================================
// Bit-mask hysteresis on one slab.
// Mask planes have a one-word zero border on every side, so the 8 neighbour reads of any word
// are always valid. pitch = words per row + 2.
// =====================================================================================
void hysteresis_slab(int w, int h, const uint8_t *labels, uint8_t *out, std::vector<size_t> &scratch) {
  if (w <= 0 || h <= 0) return;
  const int words = (w - 1) / 64 + 1, pitch = words + 2;
  const size_t plane = (size_t(h) + 2) * pitch;
  if (scratch.size() < plane * 2) scratch.resize(plane * 2);   // reuse the caller's allocation
  // Zero the border words. Packing below overwrites every interior word.
  std::fill_n(scratch.data(), pitch, 0);
  std::fill_n(scratch.data() + plane - pitch, pitch, 0);
  for (int y = 1; y <= h; ++y) {
    uint64_t *row = reinterpret_cast<uint64_t *>(scratch.data()) + size_t(y) * pitch;
    row[0] = row[pitch - 1] = 0;
  }
  uint64_t *reached = reinterpret_cast<uint64_t *>(scratch.data()) + pitch + 1;
  uint64_t *weak = reached + plane;

  // ==================== 1. PACK: 64 labels -> 2 x 64 bits ====================
  const __m256i one = _mm256_set1_epi8(1), two = _mm256_set1_epi8(2);
  weak_words.clear();
  if (weak_words.capacity() < size_t(h) * words) weak_words.reserve(size_t(h) * words);
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < words; ++x) {
      const uint8_t *p = labels + size_t(y) * w + x * 64;
      const int count = std::min(64, w - x * 64);
      const size_t i = size_t(y) * pitch + x;
      const uint64_t bits = equal_mask64(p, count, one);
      weak[i] = bits;
      reached[i] = equal_mask64(p, count, two);
      if (bits) weak_words.push_back({y, x});
    }

  // ==================== 2. SWEEP: grow reached through weak ====================
  // One word update: take reached bits of this row and the previous row in sweep order,
  // spread them one pixel left/right (with carries from the neighbouring words), keep only
  // weak pixels, then let the new bits run along the row until they stop.
  bool previous_changed = true, unfinished = false;
  for (int sweep = 0, dir = 1; sweep < 16; ++sweep, dir = -dir) {
    bool changed = false;
    auto visit = [&](int y, int x) {
      uint64_t *r = reached + size_t(y) * pitch;
      const uint64_t *adjacent = r - dir * pitch;           // row above (down sweep) or below (up sweep)
      const uint64_t allowed = weak[size_t(y) * pitch + x];
      const uint64_t seeds = r[x] | adjacent[x];
      const uint64_t neighbors = seeds | (seeds << 1) | (seeds >> 1) |
                                 ((r[x - 1] | adjacent[x - 1]) >> 63) |
                                 ((r[x + 1] | adjacent[x + 1]) << 63);
      uint64_t fresh = neighbors & allowed & ~r[x];
      if (!fresh) return;
      changed = true;
      do {   // a run of weak pixels in this word is reached in one go
        r[x] |= fresh;
        fresh = ((fresh << 1) | (fresh >> 1)) & allowed & ~r[x];
      } while (fresh);
    };
    // Photos are sparse: visiting only words that hold a weak pixel is faster.
    // Dense frames (more than half the words hold a weak pixel) scan every word.
    const bool sparse = weak_words.size() * 2 < size_t(h) * words;
    if (sparse) {
      if (dir == 1) for (const WeakWord &s : weak_words) visit(s.y, s.x);
      else for (int i = int(weak_words.size()) - 1; i >= 0; --i) visit(weak_words[i].y, weak_words[i].x);
    } else {
      for (int row = 0; row < h; ++row) {
        const int y = dir == 1 ? row : h - 1 - row;
        for (int col = 0; col < words; ++col) {
          const int x = dir == 1 ? col : words - 1 - col;
          if (weak[size_t(y) * pitch + x]) visit(y, x);
        }
      }
    }
    if (!changed && !previous_changed) break;   // two quiet sweeps (one each way): done
    previous_changed = changed;
    if (sweep == 15) unfinished = true;
  }

  // ==================== 3. UNPACK: bits -> 255 / 0 bytes ====================
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < words; ++x) {
      const uint64_t bits = reached[size_t(y) * pitch + x];
      uint8_t *p = out + size_t(y) * w + x * 64;
      const int count = std::min(64, w - x * 64);
      const __m256i low = bits_to_bytes(uint32_t(bits)), high = bits_to_bytes(uint32_t(bits >> 32));
      if (count == 64) {
        _mm256_storeu_si256((__m256i *)p, low);
        _mm256_storeu_si256((__m256i *)(p + 32), high);
      } else {   // short last word: write only the pixels that exist
        alignas(32) uint8_t tmp[64];
        _mm256_store_si256((__m256i *)tmp, low);
        _mm256_store_si256((__m256i *)(tmp + 32), high);
        std::memcpy(p, tmp, count);
      }
    }
  // ==================== 4. LONG PATHS: queue ====================
  if (unfinished) finish_frontier(w, h, labels, out, reached, weak, pitch);
}

// =====================================================================================
// Seam step: 32 pixels per iteration (vpcmpeqb + vpmovmskb), scalar tail.
// =====================================================================================
void hysteresis_collect_seams(int w, const uint8_t *row_labels, const uint8_t *row_edges,
                              const uint8_t *other_edges, size_t row_base, std::vector<size_t> &seeds) {
  const __m256i one = _mm256_set1_epi8(1), zero = _mm256_setzero_si256();
  int x = 1;
  for (; x + 31 <= w - 2; x += 32) {
    const uint32_t weak = equal_mask(row_labels + x, one) & equal_mask(row_edges + x, zero);
    if (!weak) continue;
    const __m256i around = _mm256_or_si256(_mm256_or_si256(_mm256_loadu_si256((const __m256i *)(other_edges + x - 1)),
                                                           _mm256_loadu_si256((const __m256i *)(other_edges + x))),
                                           _mm256_loadu_si256((const __m256i *)(other_edges + x + 1)));
    const uint32_t touching = ~uint32_t(_mm256_movemask_epi8(_mm256_cmpeq_epi8(around, zero)));
    for (uint32_t hit = weak & touching; hit; hit &= hit - 1) seeds.push_back(row_base + x + __builtin_ctz(hit));
  }
  for (; x < w - 1; ++x)   // tail
    if (row_labels[x] == 1 && !row_edges[x] && (other_edges[x - 1] || other_edges[x] || other_edges[x + 1]))
      seeds.push_back(row_base + x);
}
