#pragma once
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace remix::scene {
  // Which texels of a texture are not opaque, asked by rectangle: one bit a
  // texel and a summed-area table of the 16 x 16 cells that hold any. (A
  // summed-area table of the texels took 67 MiB and tens of milliseconds for a
  // 4096 x 4096 texture, on the frame that first drew it.)
  class OpaqueTexels {
    static constexpr uint32_t shift = 4;
    uint32_t width = 0, wide = 0;
    std::vector<uint64_t> bits;  // row-major, set: not opaque
    std::vector<uint32_t> cells; // (cells wide + 1) x (cells high + 1)

    // Any set bit in [first, last].
    bool any(size_t first, size_t last) const {
      const size_t a = first >> 6, b = last >> 6;
      const uint64_t head = ~0ull << (first & 63), tail = ~0ull >> (63 - (last & 63));
      if (a == b)
        return bits[a] & head & tail;
      if (bits[a] & head)
        return true;
      for (size_t i = a + 1; i < b; ++i)
        if (bits[i])
          return true;
      return bits[b] & tail;
    }
    // Cells of [x0, x1) x [y0, y1) that hold a texel that is not opaque.
    uint32_t count(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) const {
      const size_t stride = size_t(wide) + 1;
      return cells[y1 * stride + x1] + cells[y0 * stride + x0] - cells[y1 * stride + x0] - cells[y0 * stride + x1];
    }

  public:
    // value: one bit a texel, row-major, (width * height + 63) / 64 words.
    void assign(uint32_t newWidth, uint32_t height, std::vector<uint64_t> value) {
      cells.clear();
      bits.clear();
      width = newWidth;
      if (std::none_of(value.begin(), value.end(), [](uint64_t word) { return word != 0; }))
        return;
      bits = std::move(value);
      wide = (width + (1u << shift) - 1) >> shift;
      const uint32_t high = (height + (1u << shift) - 1) >> shift;
      const size_t stride = size_t(wide) + 1;
      cells.assign(stride * (size_t(high) + 1), 0);
      const size_t texels = size_t(width) * height;
      for (size_t i = 0; i < bits.size(); ++i)
        for (uint64_t word = bits[i]; word;) {
          const size_t texel = i * 64 + size_t(std::countr_zero(word));
          if (texel >= texels)
            break;
          const uint32_t x = uint32_t(texel % width), y = uint32_t(texel / width);
          cells[((y >> shift) + size_t(1)) * stride + (x >> shift) + 1] = 1;
          // On to the next cell (or the next word, or the next row).
          const size_t skip =
              std::min<size_t>((texel & 63) + ((1u << shift) - (x & ((1u << shift) - 1))), (texel & 63) + (width - x));
          word = skip >= 64 ? 0 : word & (~0ull << skip);
        }
      for (uint32_t y = 1; y <= high; ++y) {
        uint32_t row = 0;
        for (uint32_t x = 1; x <= wide; ++x) {
          row += cells[y * stride + x];
          cells[y * stride + x] = cells[(y - 1) * stride + x] + row;
        }
      }
    }
    // Every texel of [x0, x1] x [y0, y1] (inside the texture) is opaque.
    bool solid(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) const {
      if (cells.empty() || !count(x0 >> shift, y0 >> shift, (x1 >> shift) + 1, (y1 >> shift) + 1))
        return true;
      // The cells wholly inside, then what is left around them.
      constexpr uint32_t mask = (1u << shift) - 1;
      const uint32_t cx0 = (x0 + mask) >> shift, cy0 = (y0 + mask) >> shift, cx1 = (x1 + 1) >> shift,
                     cy1 = (y1 + 1) >> shift;
      const bool inside = cx0 < cx1 && cy0 < cy1;
      if (inside && count(cx0, cy0, cx1, cy1))
        return false;
      for (uint32_t y = y0; y <= y1; ++y) {
        const size_t row = size_t(y) * width;
        if (!inside || y < cy0 << shift || y >= cy1 << shift) {
          if (any(row + x0, row + x1))
            return false;
          continue;
        }
        if ((x0 < cx0 << shift && any(row + x0, row + (cx0 << shift) - 1)) ||
            (x1 >= cx1 << shift && any(row + (cx1 << shift), row + x1)))
          return false;
      }
      return true;
    }
  };
} // namespace remix::scene
