#pragma once
#include "forward/resources.h"
#include <memory>
#include <span>
#include <vector>

namespace remix::forward::opaque_batch {
  struct Source {
    const Buffer *vertices, *indices;
    uint32_t firstIndex, indexCount;
    int32_t vertexOffset;
    std::shared_ptr<const void> owner;
    bool operator==(const Source &) const = default;
  };

  // One layout per arena. Earlier frame slots hold their generation until the fence retires.
  class Arena {
  public:
    struct Range { uint32_t firstIndex; int32_t vertexOffset; };
    static std::shared_ptr<const Arena> build(VkPhysicalDevice physical, VkDevice device, uint32_t stride,
                                               std::span<const Source> sources);
    bool matches(std::span<const Source> sources) const;
    const Buffer &vertices() const { return m_vertices; }
    const Buffer &indices() const { return m_indices; }
    const Range &range(size_t i) const { return m_ranges[i]; }
    uint64_t bytes() const { return m_vertices.allocationBytes + m_indices.allocationBytes; }

  private:
    Buffer m_vertices, m_indices;
    std::vector<Source> m_sources;
    std::vector<Range> m_ranges;
  };
} // namespace remix::forward::opaque_batch
