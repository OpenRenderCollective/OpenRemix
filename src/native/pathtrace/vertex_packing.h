#pragma once
// How a traced mesh lies in card memory (shaders/mesh.glsl reads it). Vulkan-free.
//
// Positions: three floats a vertex, once, as the structure builds read them;
// the shaders read the same bytes, so a hit is interpolated between exactly the
// points that were traced. The other attributes: a TraceVertex a vertex.
//   Texture coordinates: the submitted floats.
//   Normal: octahedral, 16 bits a component; at most normalError radians off.
//     A vertex without one (zero: flat shading) stays without one.
//   Colour: 8 bits a channel, which is what games submit (scene rgba()).
// Index lists (corners, and the triangle numbers of a split surface) have
// 16-bit entries where every value fits, else 32-bit ones. Bit 0 of a list's
// offset or address says which: lists start at multiples of four.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

namespace remix::trace::detail {
  struct TraceVertex {
    float uv[2] = {};
    uint32_t normal = 0x80008000u;
    uint32_t color = 0; // red in the low byte
  };
  static_assert(sizeof(TraceVertex) == 16);

  constexpr uint32_t noNormal = 0x80008000u; // -32768 twice, which packing never writes
  constexpr float normalError = 7e-5f;       // radians: 0.004 degrees

  inline uint32_t packNormal(const float *n) {
    const float sum = std::abs(n[0]) + std::abs(n[1]) + std::abs(n[2]);
    if (!(sum > 1e-12f) || !std::isfinite(sum))
      return noNormal;
    float x = n[0] / sum, y = n[1] / sum;
    if (n[2] < 0) {
      const float folded = (1 - std::abs(y)) * (x < 0 ? -1.f : 1.f);
      y = (1 - std::abs(x)) * (y < 0 ? -1.f : 1.f);
      x = folded;
    }
    const auto snorm = [](float v) {
      // Halves away from zero; std::lround is a library call for each vertex.
      const float scaled = std::clamp(v, -1.f, 1.f) * 32767.f;
      return uint32_t(int32_t(scaled + (scaled < 0 ? -.5f : .5f))) & 0xffffu;
    };
    return snorm(x) | snorm(y) << 16;
  }

  // As mesh.glsl unpackMeshNormal: unit length, or zero.
  inline void unpackNormal(uint32_t bits, float *n) {
    if (bits == noNormal) {
      std::fill_n(n, 3, 0.f);
      return;
    }
    const auto snorm = [](uint32_t v) { return std::max(float(int16_t(uint16_t(v))) / 32767.f, -1.f); };
    float x = snorm(bits), y = snorm(bits >> 16);
    const float z = 1 - std::abs(x) - std::abs(y), under = std::max(-z, 0.f);
    x += x < 0 ? under : -under;
    y += y < 0 ? under : -under;
    const float length = std::sqrt(x * x + y * y + z * z);
    n[0] = x / length, n[1] = y / length, n[2] = z / length;
  }

  inline uint32_t packColor(const float *c) {
    uint32_t out = 0;
    for (int i = 0; i < 4; ++i)
      out |= uint32_t((c[i] > 0 ? std::min(c[i], 1.f) : 0.f) * 255.f + .5f) << (8 * i);
    return out;
  }

  // Whether every value below count fits 16-bit entries. 0xffff stays unused:
  // index buffers elsewhere give it a meaning of its own.
  constexpr bool narrowIndices(size_t count) { return count <= 0xffff; }

  // Appends a list's entries to out, which must be at a multiple of four, and
  // pads it to the next one. Returns the list's offset, tagged in bit 0.
  class IndexList {
  public:
    IndexList(std::string &out, bool narrow) : m_out(out), m_offset(out.size()), m_narrow(narrow) {}
    void add(const uint32_t *values, size_t count) {
      const size_t at = m_out.size();
      if (!m_narrow) {
        m_out.append(reinterpret_cast<const char *>(values), count * 4);
        return;
      }
      m_out.resize(at + count * 2);
      char *to = m_out.data() + at;
      for (size_t i = 0; i < count; ++i) {
        const auto value = uint16_t(values[i]);
        std::memcpy(to + i * 2, &value, 2);
      }
    }
    uint64_t finish() {
      m_out.resize((m_out.size() + 3) & ~size_t(3));
      return m_offset | uint64_t(m_narrow);
    }

  private:
    std::string &m_out;
    uint64_t m_offset;
    bool m_narrow;
  };

  constexpr uint64_t listOffset(uint64_t tagged) { return tagged & ~uint64_t(1); }
  constexpr bool listNarrow(uint64_t tagged) { return tagged & 1; }

  // One entry of a list in `content` (tests; mesh.glsl meshIndex).
  inline uint32_t listEntry(const std::string &content, uint64_t tagged, size_t i) {
    uint32_t value = 0;
    const size_t size = listNarrow(tagged) ? 2 : 4;
    std::memcpy(&value, content.data() + listOffset(tagged) + i * size, size);
    return value;
  }
} // namespace remix::trace::detail
