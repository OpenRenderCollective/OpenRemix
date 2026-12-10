#pragma once

// The shell data of SCCR displacement's layer 2 (docs/features/sccr-displacement.md): per triangle its neighbours,
// per vertex its welded shell direction and fold limits, as pathtrace/shaders/relief_shell.glsl reads them.
// Adapted from Remix Plus (RemixProjGroup/dxvk-remix) at 8086a7a1528:
// src/dxvk/rtx_render/rtx_fork_sccr_shell_cpu.{h,cpp}, the CPU copy of its GPU build (sccr_shell_adjacency.comp.slang;
// the GPU's atomics run one thread at a time here), and the layout of
// src/dxvk/shaders/rtx/pass/sccr_shell/sccr_shell_args.h (MIT; LICENSE-sccr.txt). Here the CPU build is the runtime's.
// Standard library only.
//
// The data, in dwords:
//   [0, 4)                header: triangle count T, vertex count V, flags (version in bits 0-7, weld mode in
//                         bits 8-11, kFlag*), depth-limit scale (float, always 1)
//   [4, 4 + 3T)           per triangle t, edge slot e (the edge opposite vertex e, from vertex (e + 1) % 3 to
//                         (e + 2) % 3): the neighbour across it (triangle in bits 0-29, its edge slot in bits 30-31),
//                         or a boundary (kNeighbour*)
//   [4 + 3T, 4 + 3T + 2V) per vertex: word 0 the welded shell direction (object space, on the side of the
//                         triangles' cross(p1 - p0, p2 - p0) normals) as 16+16-bit signed octahedral snorm; word 1 the
//                         fold guard's depth limits (a half float against the direction in bits 0-15, a shortened one
//                         along it in bits 20-31) and kVertexFlag* (bits 16-19)
//   [4 + 3T + 2V, 4 + 3T + 3V) per vertex: its welded id (the smallest vertex index at its position)

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

namespace remix::scene::shell {

  // The layout (the shaders mirror it in relief_shell.glsl).
  constexpr uint32_t kHeaderDwords = 4;
  constexpr uint32_t kHeaderFlags = 2;
  constexpr uint32_t kVersion = 3;
  constexpr uint32_t kWeldModeShift = 8;
  constexpr uint32_t kWeldGrid = 1;
  constexpr uint32_t kFlagHasBoundary = 1u << 16;
  constexpr uint32_t kFlagFoldsClamped = 1u << 17;
  constexpr uint32_t kFlagWeldOverflow = 1u << 18;
  constexpr uint32_t kFlagDegenerateDirections = 1u << 19;
  constexpr uint32_t kFlagNonManifold = 1u << 20;
  constexpr uint32_t kFlagFlippedWinding = 1u << 21;
  constexpr uint32_t kNeighbourNone = 0xFFFFFFFFu;
  constexpr uint32_t kNeighbourNonManifold = 0x3FFFFFFFu;
  constexpr uint32_t kNeighbourFlipped = 0x7FFFFFFFu;
  constexpr uint32_t kNeighbourDegenerate = 0xBFFFFFFFu;
  constexpr uint32_t kNeighbourTriangleMask = 0x3FFFFFFFu;
  constexpr uint32_t kNeighbourSlotShift = 30;
  constexpr uint32_t kVertexFlagDegenerate = 1u << 17;
  constexpr uint32_t kVertexFlagUnwelded = 1u << 18;
  constexpr uint32_t kVertexFlagCanonical = 1u << 19;
  constexpr float kNoLimit = 65504.0f;
  constexpr uint32_t kVertexLimitMask = 0xFFFFu;
  constexpr uint32_t kVertexOutwardLimitShift = 20u;
  constexpr uint32_t kVertexOutwardLimitMask = 0xFFFu;
  constexpr float kFoldMargin = 0.75f;
  constexpr uint32_t kVertexSlotDwords = 10;
  constexpr uint32_t kEdgeSlotDwords = 5;

  inline bool isBoundary(uint32_t word) { return (word & kNeighbourTriangleMask) == kNeighbourTriangleMask; }

  // The build.
  constexpr uint32_t kMaxProbes = 128;
  constexpr uint32_t kInvalidSlot = 0xFFFFFFFFu;
  constexpr float kFixedPointScale = 10000.0f;
  constexpr float kDegenerateSum = 0.05f;
  constexpr float kPi = 3.14159265358979f;
  constexpr float kFoldMinCosine = 1e-3f;
  constexpr float kInfinity = std::numeric_limits<float>::infinity();

  struct Float3 {
    float x, y, z;
  };

  inline Float3 operator-(Float3 a, Float3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
  inline Float3 operator+(Float3 a, Float3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
  inline Float3 operator*(Float3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
  inline float dot(Float3 a, Float3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
  inline Float3 cross(Float3 a, Float3 b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
  }
  inline float length(Float3 a) { return std::sqrt(dot(a, a)); }

  inline uint32_t asUint(float value) {
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
  }

  inline float asFloat(uint32_t bits) {
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
  }

  struct Mesh {
    std::vector<Float3> positions;
    // Empty: non-indexed (triangle t is vertices 3t..3t+2).
    std::vector<uint32_t> indices;

    uint32_t triangleCount() const { return uint32_t((indices.empty() ? positions.size() : indices.size()) / 3); }
  };

  struct Result {
    std::vector<uint32_t> data;
    std::vector<std::pair<float, float>> depthLimits;
    uint32_t triangles = 0;
    uint32_t vertices = 0;

    uint32_t flags() const { return data[kHeaderFlags]; }
    uint32_t neighbour(uint32_t t, uint32_t e) const { return data[kHeaderDwords + 3 * t + e]; }
    uint32_t vertexWord(uint32_t v, uint32_t w) const {
      return data[kHeaderDwords + 3 * size_t(triangles) + 2 * size_t(v) + w];
    }

    uint32_t boundaryEdges() const {
      uint32_t count = 0;
      for (uint32_t t = 0; t < triangles; ++t) {
        for (uint32_t e = 0; e < 3; ++e) {
          count += isBoundary(neighbour(t, e)) ? 1u : 0u;
        }
      }
      return count;
    }
  };

  // The shell data of a mesh. weldCell: positions weld when they round to the same point of a grid of that spacing
  // (object units); 0 welds equal positions only.
  // The vertex words carry the fold limits as the GPU writes them (half floats); depthLimits keeps them as floats.
  Result build(const Mesh &mesh, float weldCell = 0.0f);

  // The welded direction of vertex word 0 (octahedral snorm16x2).
  Float3 decodeDirection(uint32_t packed);

  // IEEE half conversions (round to nearest even, as f32tof16 on the GPU; f16tof32).
  uint16_t f32tof16(float value);
  float f16tof32(uint16_t bits);

} // namespace remix::scene::shell
