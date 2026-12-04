#pragma once
#include "forward/resources.h"
#include <array>
#include <chrono>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace remix::forward::depth_batch {
  using Position = std::array<float, 3>;
  // The upper bit selects an identity transform. In that case the low bits
  // carry raster flags instead of an index into the material table.
  constexpr uint32_t identityTransform = 1u << 31;
  constexpr uint32_t rejectBackfaces = 1u << 4;
  constexpr uint32_t indirectRangeBytes = 32;
  struct FrustumBounds {
    Position minimum, maximum;
    bool operator==(const FrustumBounds &) const = default;
  };
  struct Source {
    const Buffer *vertices = nullptr, *indices = nullptr;
    uint32_t stride = 0, firstIndex = 0, indexCount = 0;
    int32_t vertexOffset = 0;
    uint32_t vertexTag = 0;
    bool visible = false;
    // Keeps immutable source buffers alive, including derived lightmap meshes.
    std::shared_ptr<const void> owner;
    std::optional<FrustumBounds> frustumBounds;
    bool rasterVisible = false;
  };
  // Each fenced slot owns its camera-dependent indices and transform tags.
  // Slots can share an immutable packed geometry generation.
  class Batch {
    struct Geometry;

  public:
    using GeometryCache = std::weak_ptr<const Geometry>;
    static constexpr uint64_t maximumBytes = 32ull << 20;
    Batch(VkPhysicalDevice physical, VkDevice device, uint64_t budget = maximumBytes,
          uint32_t indirectLimit = 0);
    bool prepare(std::span<const Source> sources, GeometryCache &cache);
    const Buffer &positions() const { return *residentPositions(); }
    const Buffer *residentPositions() const;
    uint64_t residentBytes() const;
    const Buffer &tags() const { return *m_tags; }
    const Buffer &indices() const;
    const Buffer &indirectRanges() const;
    const Buffer &visibility() const { return *m_visibility; }
    const Buffer &indirect() const { return *m_indirect; }
    uint32_t indirectCount() const;
    uint32_t frustumSources() const;
    uint32_t indexCount() const { return m_indexCount; }
    uint32_t visibleSources() const { return m_visibleSources; }
    uint64_t bytes() const;

  private:
    std::shared_ptr<const Geometry> pack(std::span<const Source> sources) const;
    VkPhysicalDevice m_physical;
    VkDevice m_device;
    uint64_t m_budget;
    uint32_t m_indirectLimit;
    std::shared_ptr<const Geometry> m_geometry;
    std::unique_ptr<Buffer> m_tags, m_indices, m_visibility, m_indirect;
    std::vector<Source> m_rejected;
    std::vector<std::optional<uint32_t>> m_uploadedTags;
    std::vector<uint8_t> m_lastVisibility;
    std::vector<uint8_t> m_lastMask;
    std::chrono::steady_clock::time_point m_retryAt{};
    uint32_t m_indexCount = 0, m_visibleSources = 0;
    bool m_indicesCurrent = false;
  };
} // namespace remix::forward::depth_batch
