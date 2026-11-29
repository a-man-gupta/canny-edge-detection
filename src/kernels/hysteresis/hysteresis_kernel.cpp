// Hysteresis on a slab: grow strong edges through eight-connected weak labels.
#include "hysteresis_kernel.hpp"
#include <algorithm>
#include <atomic>
#include <immintrin.h>

template<bool exact_masks, bool zero_side_borders>
static void track(int, int, const uint8_t*, uint8_t*, std::vector<size_t>&);
__attribute__((target("avx512bw,avx512vl"))) static bool
track256(int, const uint8_t*, uint8_t*, std::vector<size_t>&);
__attribute__((target("avx512bw,avx512vl"))) static bool
hysteresis_words(int, int, const uint8_t*, uint8_t*, std::vector<size_t>&);

void hysteresis_slab(int w, int h, const uint8_t *labels, uint8_t *edges,
                     std::vector<size_t> &queue) {
  if (w > 0 && h > 0 && __builtin_cpu_supports("avx512bw") &&
      (w == 256 ? track256(h, labels, edges, queue)
                : hysteresis_words(w, h, labels, edges, queue)))
    return;
  track<true, true>(w, h, labels, edges, queue);
}

// Queue only the unreached weak pixels touching the partially propagated mask.
static void finish_frontier(int w, int h, const uint8_t *labels, uint8_t *out,
                            const uint64_t *reached, const uint64_t *weak, int pitch) {
  static thread_local std::vector<size_t> frontier;
  frontier.clear();
  const int words = (w - 1) / 64 + 1;
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < words; ++x) {
      size_t i = size_t(y)*pitch+x;
      uint64_t pending = weak[i] & ~reached[i];
      if (!pending) continue;
      uint64_t adjacent = 0;
      for (int dy = std::max(-1,-y); dy <= std::min(1,h-1-y); ++dy) {
        const auto *row = reached + size_t(y+dy)*pitch;
        adjacent |= row[x] | (row[x]<<1) | (row[x]>>1);
        if (x) adjacent |= row[x-1]>>63;
        if (x+1<words) adjacent |= row[x+1]<<63;
      }
      for (uint64_t bits = adjacent & pending; bits; bits &= bits-1) {
        size_t p = size_t(y)*w + x*64 + __builtin_ctzll(bits);
        out[p] = 255;
        frontier.push_back(p);
      }
    }
  }
  for (size_t k=0; k<frontier.size(); ++k) {
    size_t p=frontier[k];
    int y=p/w, x=p%w;
    for (int dy=std::max(-1,-y); dy<=std::min(1,h-1-y); ++dy)
      for (int dx=std::max(-1,-x); dx<=std::min(1,w-1-x); ++dx) {
        size_t q=size_t(y+dy)*w+x+dx;
        if (labels[q]==1 && !out[q]) { out[q]=255; frontier.push_back(q); }
      }
  }
}

struct WeakWord { int y, x; };
static thread_local std::vector<WeakWord> weak_words;

// Pack labels, propagate reachability, then write the edge bytes.
__attribute__((target("avx512bw,avx512vl"))) static bool
hysteresis_words(int w, int h, const uint8_t *labels, uint8_t *out,
                 std::vector<size_t> &scratch) {
  const int words = (w - 1) / 64 + 1, pitch = words + 2;
  const size_t plane = (size_t(h) + 2) * pitch;
  // A one-word border makes all eight neighbor reads valid. Reuse the caller's
  // allocation.
  if (scratch.size() < plane * 2) scratch.resize(plane * 2);
  // Packing overwrites both interiors. Only the reached plane reads halo words.
  std::fill_n(scratch.data(), pitch, 0);
  std::fill_n(scratch.data() + plane - pitch, pitch, 0);
  for (int y = 1; y <= h; ++y) {
    auto *row = scratch.data() + size_t(y) * pitch;
    row[0] = row[pitch - 1] = 0;
  }
  uint64_t *reached = scratch.data() + pitch + 1;
  uint64_t *weak = reached + plane;
  const auto one = _mm512_set1_epi8(1), two = _mm512_set1_epi8(2);
  weak_words.clear();
  if (weak_words.capacity() < size_t(h) * words) weak_words.reserve(size_t(h) * words);
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < words; ++x) {
      const auto *p = labels + size_t(y) * w + x * 64;
      const int count = std::min(64, w - x*64);
      const auto values = count == 64 ? _mm512_loadu_si512(p) : _mm512_maskz_loadu_epi8((1ULL<<count)-1,p);
      size_t i = size_t(y) * pitch + x;
      uint64_t bits = _mm512_cmpeq_epi8_mask(values, one);
      weak[i] = bits;
      reached[i] = _mm512_cmpeq_epi8_mask(values, two);
      if (bits) weak_words.push_back({y, x});
    }
  // Empty groups cannot become edges. Photos are sparse enough that sweeping only the
  // weak groups is faster; dense frames keep the plain row scan.
  const bool sparse = weak_words.size() * 2 < size_t(h) * words;
  // The bounded sweeps leave long winding paths to the linear-time queue.
  bool previous_changed = true, resume = false;
  for (int sweep = 0, dir = 1; sweep < 16; ++sweep, dir = -dir) {
    bool changed = false;
    auto visit = [&](int y, int x) {
      uint64_t *r = reached + size_t(y) * pitch;
      const auto *adjacent = r - dir * pitch;
      const uint64_t allowed = weak[size_t(y) * pitch + x];
      uint64_t seeds = r[x] | adjacent[x];
      uint64_t neighbors = seeds | (seeds << 1) | (seeds >> 1) |
                           ((r[x - 1] | adjacent[x - 1]) >> 63) |
                           ((r[x + 1] | adjacent[x + 1]) << 63);
      uint64_t fresh = neighbors & allowed & ~r[x];
      if (!fresh) return;
      changed = true;
      do {
        r[x] |= fresh;
        fresh = ((fresh << 1) | (fresh >> 1)) & allowed & ~r[x];
      } while (fresh);
    };
    if (sparse) {
      if (dir == 1)
        for (auto s : weak_words) visit(s.y, s.x);
      else
        for (int i = int(weak_words.size()) - 1; i >= 0; --i) visit(weak_words[i].y, weak_words[i].x);
    } else for (int row = 0; row < h; ++row) {
      int y = dir == 1 ? row : h - 1 - row;
      uint64_t *r = reached + size_t(y) * pitch;
      const auto *adjacent = r - dir * pitch;
      for (int col = 0; col < words; ++col) {
        int x = dir == 1 ? col : words - 1 - col;
        const uint64_t allowed = weak[size_t(y) * pitch + x];
        if (!allowed) continue;
        uint64_t seeds = r[x] | adjacent[x];
        uint64_t neighbors = seeds | (seeds << 1) | (seeds >> 1) |
                             ((r[x - 1] | adjacent[x - 1]) >> 63) |
                             ((r[x + 1] | adjacent[x + 1]) << 63);
        uint64_t fresh = neighbors & allowed & ~r[x];
        if (!fresh)
          continue;
        changed = true;
        do {
          r[x] |= fresh;
          fresh = ((fresh << 1) | (fresh >> 1)) & allowed & ~r[x];
        } while (fresh);
      }
    }
    if (!changed && !previous_changed)
      break;
    previous_changed = changed;
    if (sweep == 15) resume = true;
  }
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < words; ++x) {
      uint64_t bits = reached[size_t(y) * pitch + x];
      auto *p = out + size_t(y) * w + x * 64;
      const int count = std::min(64, w - x*64);
      auto bytes = _mm512_maskz_set1_epi8(bits, -1);
      if (count == 64) _mm512_storeu_si512(p, bytes);
      else _mm512_mask_storeu_epi8(p,(1ULL<<count)-1,bytes);
    }
  if (resume) finish_frontier(w,h,labels,out,reached,weak,pitch);
  return true;
}

__attribute__((target("avx512bw,avx512vl")))
void hysteresis_collect_seams(int w, const uint8_t *row_labels, const uint8_t *row_edges,
                              const uint8_t *other_edges, size_t row_base, std::vector<size_t> &seeds) {
  const __m512i one = _mm512_set1_epi8(1), zero = _mm512_setzero_si512();
  int x = 1;
  for (; x + 63 <= w - 2; x += 64) {
    __mmask64 weak = _mm512_cmpeq_epi8_mask(_mm512_loadu_si512(row_labels + x), one);
    weak &= _mm512_cmpeq_epi8_mask(_mm512_loadu_si512(row_edges + x), zero);
    __m512i around = _mm512_or_si512(_mm512_loadu_si512(other_edges + x - 1),
                                     _mm512_loadu_si512(other_edges + x));
    around = _mm512_or_si512(around, _mm512_loadu_si512(other_edges + x + 1));
    __mmask64 hit = weak & _mm512_cmpneq_epi8_mask(around, zero);
    while (hit) {
      seeds.push_back(row_base + x + __builtin_ctzll(hit));
      hit &= hit - 1;
    }
  }
  for (; x < w - 1; ++x)
    if (row_labels[x] == 1 && !row_edges[x] &&
        (other_edges[x - 1] || other_edges[x] || other_edges[x + 1]))
      seeds.push_back(row_base + x);
}

#include "detail/hysteresis_support.inc"
