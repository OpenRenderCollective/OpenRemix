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
//                         fold guard's depth limits, never above a closed body's cap (a half float against the
//                         direction in bits 0-15, a shortened one along it in bits 20-31) and kVertexFlag* (bits 16-19)
//   [4 + 3T + 2V, 4 + 3T + 3V) per vertex: how far along the mesh its nearest boundary edge lies (a float, object
//                         units; 0 on one, infinite without one), where the relief fades out (Remix Plus keeps the
//                         welded id here, which nothing reads)

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace remix::scene::shell {

  // The layout (the shaders mirror it in relief_shell.glsl).
  constexpr uint32_t kHeaderDwords = 4;
  constexpr uint32_t kHeaderFlags = 2;
  constexpr uint32_t kVersion = 4; // (Remix Plus: 3, without the border distances)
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
  // A closed body (a stone) keeps relief of at most this share of its size, 3 x volume / area (a ball's radius), in the
  // fold guard's limits; a part of the mesh counts as closed while its triangles' area vectors sum to at most
  // kBodyOpen of its area (0: closed, or a tube; a ball without its lowest quarter 0.25; flat ground 1).
  constexpr float kBodyDepth = 0.1f;
  constexpr float kBodyOpen = 0.25f;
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

    float borderDistance(uint32_t v) const {
      return asFloat(data[kHeaderDwords + 3 * size_t(triangles) + 2 * size_t(vertices) + v]);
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
  // cancel: once it is true the build ends early, without data.
  // bodyDepth: the closed bodies' cap (0: the fold limits alone, for the tests).
  Result build(const Mesh &mesh, float weldCell = 0.0f, const std::atomic<bool> *cancel = nullptr,
               float bodyDepth = kBodyDepth);

  // The welded direction of vertex word 0 (octahedral snorm16x2).
  Float3 decodeDirection(uint32_t packed);

  // IEEE half conversions (round to nearest even, as f32tof16 on the GPU; f16tof32).
  uint16_t f32tof16(float value);
  float f16tof32(uint16_t bits);

  // The weld grid of rtx.displacement.shell.weldEpsilon: that fraction of the mesh's bounding box diagonal (0 without
  // a valid box or with epsilon 0: exact positions weld).
  float weldCell(const Mesh &mesh, float epsilon);

  // The data's size: header, neighbour words, vertex words and border distances.
  inline size_t bytesFor(uint32_t triangles, uint32_t vertices) {
    return (size_t(kHeaderDwords) + 3 * size_t(triangles) + 3 * size_t(vertices)) * sizeof(uint32_t);
  }

  // A mesh the shell can be built for: at least one triangle, fewer than the neighbour word's 2^30, indices in range.
  bool supported(const Mesh &mesh);

  // Which surfaces get shell data: a displaced material (scene::displacedMaterial) on static geometry. Skinned and
  // streamed (vertex-animated) meshes keep layer 1 only.
  enum class Eligibility { Eligible, NotDisplaced, Dynamic };
  inline Eligibility classify(bool displaced, bool deforms) {
    return !displaced ? Eligibility::NotDisplaced : deforms ? Eligibility::Dynamic : Eligibility::Eligible;
  }

  // What a build reads: the positions and indices (by hash) and their counts, and the weld tolerance.
  struct Key {
    uint64_t positions = 0, indices = 0;
    uint32_t vertices = 0, triangles = 0;
    float weldEpsilon = 0;
    bool operator==(const Key &) const = default;
  };
  struct KeyHash {
    size_t operator()(const Key &key) const;
  };
  Key keyOf(const Mesh &mesh, float weldEpsilon);

  // The built shell data by content (Remix Plus's SccrShellManager cache, without its GPU parts): the backend uploads
  // each build (relief_shell_builds.h) and keeps the buffer in Entry::payload; the geometries using it hold the entry.
  // The cap counts every cached entry: to make room, entries no one else holds go first, least recently used first; a
  // mesh whose data still does not fit keeps layer 1 and tries again after retryFrames. Not thread safe: the frame's
  // thread calls everything.
  class Cache {
  public:
    struct Entry {
      std::shared_ptr<void> payload; // the backend's buffer
      uint64_t address = 0;          // its device address (Surface.shell)
      size_t bytes = 0;
      uint64_t lastUse = 0; // frame
    };
    struct Statistics {
      uint32_t cached = 0;
      uint64_t bytes = 0;
    };
    static constexpr uint64_t retryFrames = 60;

    void setMaxBytes(size_t bytes) { m_maxBytes = bytes; }
    size_t maxBytes() const { return m_maxBytes; }
    // The entry of key, marked used in frame; null when not built.
    std::shared_ptr<Entry> find(const Key &key, uint64_t frame);
    // Room for bytes under the cap, evicting entries only the cache holds (their payloads go to released, for the
    // backend to free once the GPU is done with them; their keys to evicted). False when it does not fit.
    bool reserve(size_t bytes, std::vector<std::shared_ptr<void>> &released, std::vector<Key> *evicted = nullptr);
    // The most reserve() could make room for now.
    size_t room() const;
    std::shared_ptr<Entry> insert(const Key &key, std::shared_ptr<void> payload, uint64_t address, size_t bytes,
                                  uint64_t frame);
    // Drops everything; the payloads go to released.
    void clear(std::vector<std::shared_ptr<void>> &released);
    Statistics statistics() const;

  private:
    size_t m_maxBytes = size_t(128) << 20, m_bytes = 0;
    std::unordered_map<Key, std::shared_ptr<Entry>, KeyHash> m_entries;
  };

  // What the settings panel shows (published by the path tracer once per frame; zero elsewhere, as on Metal):
  // displaced surfaces on static geometry in the frame's surface table, those with shell data, those whose data is
  // being made or handed over, those near enough that found the cache full, meshes that cannot have any, and the cache.
  struct Status {
    std::atomic<bool> active{false};
    std::atomic<uint32_t> surfaces{0}, ready{0}, pending{0}, overBudget{0}, unsupported{0}, cached{0};
    std::atomic<uint64_t> bytes{0};
  };
  inline Status status;

} // namespace remix::scene::shell
