#include "wayland_video_scaler.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#ifdef __SSE2__
#include <emmintrin.h>
#endif

namespace {
constexpr int kWeightBits = 10;
constexpr int kWeight = 1 << kWeightBits;
constexpr int kRowBits = 6;
constexpr int kRowShift = kWeightBits - kRowBits;
constexpr int kOutputShift = kWeightBits + kRowBits;

double mitchell(double x) {
  x = std::abs(x);
  if (x < 1) return ((7 * x - 12) * x * x + 16.0 / 3) / 6;
  if (x < 2) return (((-7.0 / 3 * x + 12) * x - 20) * x + 32.0 / 3) / 6;
  return 0;
}

int clip_channel(int value) { return std::min(255, std::max(0, value)); }

#ifdef __SSE2__
__m128i pair_weights(int16_t first, int16_t second) {
  return _mm_set_epi16(second, first, second, first, second, first, second, first);
}

__m128i filter_channels(__m128i a, __m128i b, __m128i c, __m128i d,
                        __m128i first, __m128i second) {
  return _mm_add_epi32(_mm_madd_epi16(_mm_unpacklo_epi16(a, b), first),
                       _mm_madd_epi16(_mm_unpacklo_epi16(c, d), second));
}

__m128i unpack_pixel(const uint8_t* bytes) {
  int32_t pixel;
  std::memcpy(&pixel, bytes, sizeof(pixel));
  return _mm_unpacklo_epi8(_mm_cvtsi32_si128(pixel), _mm_setzero_si128());
}

__m128i finish_channels(__m128i samples) {
  return _mm_srai_epi32(_mm_add_epi32(samples, _mm_set1_epi32(1 << (kOutputShift - 1))),
                        kOutputShift);
}
#endif
}  // namespace

WaylandVideoScaler::WaylandVideoScaler(int source_width, int source_height,
                                       int width, int height)
    : source_width_(source_width),
      columns_(make_taps(source_width, width)),
      rows_(make_taps(source_height, height)) {}

std::vector<WaylandVideoScaler::Taps> WaylandVideoScaler::make_taps(int source, int target) {
  std::vector<Taps> result(target);
  for (int i = 0; i < target; ++i) {
    const double center = (i + 0.5) * source / target - 0.5;
    const int left = std::floor(center);
    int sum = 0;
    for (int j = 0; j < 4; ++j) {
      const int index = left + j - 1;
      result[i].index[j] = std::max(0, std::min(source - 1, index));
      result[i].weight[j] = source == target ? (j == 1 ? kWeight : 0)
                                            : std::lround(kWeight * mitchell(center - index));
      sum += result[i].weight[j];
    }
    // Keep flat colors exact after quantizing the coefficients.
    result[i].weight[1] += kWeight - sum;
  }
  return result;
}

void WaylandVideoScaler::scale_row(const uint8_t* rgba, int16_t* row) const {
  for (const auto& taps : columns_) {
#ifdef __SSE2__
    const auto sum = filter_channels(unpack_pixel(rgba + taps.index[0] * 4),
                                     unpack_pixel(rgba + taps.index[1] * 4),
                                     unpack_pixel(rgba + taps.index[2] * 4),
                                     unpack_pixel(rgba + taps.index[3] * 4),
                                     pair_weights(taps.weight[0], taps.weight[1]),
                                     pair_weights(taps.weight[2], taps.weight[3]));
    const auto scaled = _mm_srai_epi32(_mm_add_epi32(sum, _mm_set1_epi32(1 << (kRowShift - 1))),
                                       kRowShift);
    _mm_storel_epi64(reinterpret_cast<__m128i*>(row), _mm_packs_epi32(scaled, scaled));
#else
    for (int c = 0; c < 4; ++c) {
      int sum = 0;
      for (int j = 0; j < 4; ++j) sum += taps.weight[j] * rgba[taps.index[j] * 4 + c];
      row[c] = (sum + (1 << (kRowShift - 1))) >> kRowShift;
    }
#endif
    row += 4;
  }
}

void WaylandVideoScaler::scale(const uint8_t* rgba, uint32_t* destination, int stride) const {
  // Each output row needs at most four consecutive source rows. Keep the
  // resized rows that are also needed by the next output row.
  thread_local std::vector<int16_t> scratch;
  const int width = columns_.size();
  const int pitch = width * 4;
  scratch.resize(pitch * 4);
  std::array<int, 4> cached_index = {{-1, -1, -1, -1}};
  for (const auto& taps : rows_) {
    std::array<const int16_t*, 4> rows;
    for (int j = 0; j < 4; ++j) {
      const int index = taps.index[j];
      const int slot = index % 4;
      auto* cached_row = scratch.data() + slot * pitch;
      if (cached_index[slot] != index) {
        scale_row(rgba + size_t(index) * source_width_ * 4, cached_row);
        cached_index[slot] = index;
      }
      rows[j] = cached_row;
    }
    int x = 0;
#ifdef __SSE2__
    const auto first = pair_weights(taps.weight[0], taps.weight[1]);
    const auto second = pair_weights(taps.weight[2], taps.weight[3]);
    for (; x + 1 < width; x += 2) {
      const auto a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(rows[0] + x * 4));
      const auto b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(rows[1] + x * 4));
      const auto c = _mm_loadu_si128(reinterpret_cast<const __m128i*>(rows[2] + x * 4));
      const auto d = _mm_loadu_si128(reinterpret_cast<const __m128i*>(rows[3] + x * 4));
      const auto low = finish_channels(filter_channels(a, b, c, d, first, second));
      const auto high = finish_channels(filter_channels(_mm_srli_si128(a, 8), _mm_srli_si128(b, 8),
                                                         _mm_srli_si128(c, 8), _mm_srli_si128(d, 8),
                                                         first, second));
      const auto words = _mm_packs_epi32(low, high);
      const auto rgba_pixels = _mm_packus_epi16(words, words);
      // Convert RGBA bytes to little-endian XRGB8888 for wl_shm.
      const auto red = _mm_slli_epi32(_mm_and_si128(rgba_pixels, _mm_set1_epi32(0xff)), 16);
      const auto green = _mm_and_si128(rgba_pixels, _mm_set1_epi32(0xff00));
      const auto blue = _mm_and_si128(_mm_srli_epi32(rgba_pixels, 16), _mm_set1_epi32(0xff));
      _mm_storel_epi64(reinterpret_cast<__m128i*>(destination + x),
                       _mm_or_si128(_mm_or_si128(red, green), blue));
    }
#endif
    for (; x < width; ++x) {
      uint32_t pixel = 0;
      for (int c = 0; c < 3; ++c) {
        int sum = 0;
        for (int j = 0; j < 4; ++j) sum += taps.weight[j] * rows[j][x * 4 + c];
        pixel = (pixel << 8) | clip_channel((sum + (1 << (kOutputShift - 1))) >> kOutputShift);
      }
      destination[x] = pixel;
    }
    destination += stride;
  }
}
