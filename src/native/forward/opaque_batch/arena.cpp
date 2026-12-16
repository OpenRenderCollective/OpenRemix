#include "forward/opaque_batch/arena.h"
#include <algorithm>
#include <cstring>
#include <limits>

namespace remix::forward::opaque_batch {
  std::shared_ptr<const Arena> Arena::build(VkPhysicalDevice physical, VkDevice device, uint32_t stride,
                                            std::span<const Source> sources) {
    constexpr uint64_t budget = 32ull << 20;
    if (!stride || sources.empty()) return {};
    auto arena = std::make_shared<Arena>();
    std::vector<std::byte> vertices;
    std::vector<uint32_t> indices;
    for (const auto &source : sources) {
      if (!source.owner || !source.vertices || !source.indices || !source.vertices->mapped ||
          !source.indices->mapped || !source.indexCount ||
          uint64_t(source.firstIndex) + source.indexCount > source.indices->capacity / sizeof(uint32_t))
        return {};
      const auto *input = static_cast<const uint32_t *>(source.indices->mapped) + source.firstIndex;
      const auto [minimum, maximum] = std::minmax_element(input, input + source.indexCount);
      const auto first = int64_t(*minimum) + source.vertexOffset;
      const auto last = int64_t(*maximum) + source.vertexOffset;
      if (first < 0 || uint64_t(last) >= source.vertices->capacity / stride) return {};
      const auto vertexBytes = uint64_t(last - first + 1) * stride;
      if (vertices.size() + vertexBytes + (indices.size() + uint64_t(source.indexCount)) * sizeof(uint32_t) > budget)
        return {};
      arena->m_ranges.push_back({uint32_t(indices.size()), int32_t(vertices.size() / stride)});
      const auto destination = vertices.size();
      vertices.resize(destination + vertexBytes);
      std::memcpy(vertices.data() + destination,
                  static_cast<const std::byte *>(source.vertices->mapped) + size_t(first) * stride, size_t(vertexBytes));
      for (uint32_t i = 0; i < source.indexCount; ++i)
        indices.push_back(input[i] - *minimum);
    }
    arena->m_vertices.create(physical, device, vertices.size(), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    arena->m_vertices.write(vertices.data(), vertices.size());
    arena->m_indices.create(physical, device, indices.size() * sizeof(uint32_t), VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
    arena->m_indices.write(indices.data(), indices.size() * sizeof(uint32_t));
    arena->m_sources.assign(sources.begin(), sources.end());
    return arena;
  }

  bool Arena::matches(std::span<const Source> sources) const {
    return std::equal(sources.begin(), sources.end(), m_sources.begin(), m_sources.end());
  }
} // namespace remix::forward::opaque_batch
