#pragma once

#include <array>
#include <cstdint>
#include <vector>

// The same Mitchell–Netravali cubic kernel used by Flutter's Skia High mode.
// Writes XRGB8888 at the final physical size of the Wayland video layer.
class WaylandVideoScaler {
 public:
  WaylandVideoScaler(int source_width, int source_height, int width, int height);
  void scale(const uint8_t* rgba, uint32_t* destination, int stride) const;

 private:
  struct Taps {
    std::array<int, 4> index;
    std::array<int16_t, 4> weight;
  };

  static std::vector<Taps> make_taps(int source, int target);
  void scale_row(const uint8_t* rgba, int16_t* row) const;

  int source_width_;
  std::vector<Taps> columns_;
  std::vector<Taps> rows_;
};
