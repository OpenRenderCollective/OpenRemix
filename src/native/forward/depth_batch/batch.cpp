#include "forward/depth_batch/batch.h"
#include <algorithm>
#include <cstring>
#include <limits>

namespace remix::forward::depth_batch {
  namespace {
    bool sameGeometry(const Source &a, const Source &b) {
      return a.vertices == b.vertices && a.indices == b.indices && a.stride == b.stride &&
          a.firstIndex == b.firstIndex && a.indexCount == b.indexCount &&
          a.vertexOffset == b.vertexOffset && a.owner == b.owner && a.frustumBounds == b.frustumBounds;
    }
    uint8_t visibilityMask(const Source &source) {
      return source.frustumBounds ? (source.rasterVisible ? 2 : 0) : uint8_t(source.visible);
    }
    struct IndirectRange {
      Position minimum;
      uint32_t firstIndex;
      Position maximum;
      uint32_t indexCount;
    };
    static_assert(sizeof(IndirectRange) == indirectRangeBytes);
    void ensure(std::unique_ptr<Buffer> &buffer, VkPhysicalDevice physical, VkDevice device, size_t bytes,
                VkBufferUsageFlags usage, Buffer::Memory memory = Buffer::Memory::Host) {
      if (!buffer || buffer->capacity != bytes) {
        auto next = std::make_unique<Buffer>();
        next->create(physical, device, bytes, usage, memory);
        buffer = std::move(next);
      }
    }
  }
  Batch::Batch(VkPhysicalDevice physical, VkDevice device, uint64_t budget, uint32_t indirectLimit)
      : m_physical(physical), m_device(device), m_budget(std::min(budget, maximumBytes)),
        m_indirectLimit(indirectLimit) {}
  struct Batch::Geometry {
    struct Range {
      uint32_t vertex, vertices, index, indices;
    };
    Buffer positions;
    Buffer residentIndices, indirectRanges;
    std::vector<Source> sources;
    std::vector<Range> ranges;
    std::vector<uint32_t> allIndices;
    uint64_t requiredBytes = 0;
    uint32_t frustumSources = 0;

    bool matches(std::span<const Source> input) const {
      return std::equal(input.begin(), input.end(), sources.begin(), sources.end(), sameGeometry);
    }
  };
  std::shared_ptr<const Batch::Geometry> Batch::pack(std::span<const Source> sources) const {
    auto geometry = std::make_shared<Geometry>();
    std::vector<Position> positions;
    auto &indices = geometry->allIndices;
    for (const auto &source : sources) {
      if (!source.owner || !source.vertices || !source.indices || source.stride < sizeof(Position) ||
          !source.vertices->mapped || !source.indices->mapped || !source.indexCount || source.indexCount % 3 != 0 ||
          source.vertices->device != m_device || source.indices->device != m_device ||
          uint64_t(source.firstIndex) + source.indexCount > source.indices->capacity / 4) return {};
      const auto *input = static_cast<const uint32_t *>(source.indices->mapped) + source.firstIndex;
      int64_t low = std::numeric_limits<int64_t>::max(), high = -1;
      for (uint32_t i = 0; i < source.indexCount; ++i) {
        const int64_t vertex = int64_t(input[i]) + source.vertexOffset;
        low = std::min(low, vertex);
        high = std::max(high, vertex);
      }
      if (low < 0 || high < low || uint64_t(high) >= source.vertices->capacity / source.stride) return {};
      const uint64_t vertices = uint64_t(high - low + 1);
      const uint64_t nextVertices = positions.size() + vertices, nextIndices = indices.size() + source.indexCount;
      const auto bytes = nextVertices * (sizeof(Position) + sizeof(uint32_t)) + nextIndices * sizeof(uint32_t);
      if (nextVertices > UINT32_MAX || nextIndices > UINT32_MAX || bytes > m_budget)
        return {};
      geometry->requiredBytes = bytes;
      const uint32_t firstVertex = uint32_t(positions.size());
      geometry->ranges.push_back({firstVertex, uint32_t(vertices), uint32_t(indices.size()), source.indexCount});
      positions.resize(size_t(nextVertices));
      for (uint32_t i = 0; i < vertices; ++i)
        std::memcpy(positions[firstVertex + i].data(),
            static_cast<const std::byte *>(source.vertices->mapped) + (size_t(low) + i) * source.stride,
            sizeof(Position));
      for (uint32_t i = 0; i < source.indexCount; ++i)
        indices.push_back(uint32_t(int64_t(input[i]) + source.vertexOffset - low) + firstVertex);
    }
    if (positions.empty()) return {};
    geometry->positions.create(m_physical, m_device, positions.size() * sizeof(Position),
                               VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    geometry->positions.write(positions.data(), positions.size() * sizeof(Position));
    const uint64_t indirectBytes = sources.size() * (sizeof(IndirectRange) +
        sizeof(uint32_t) + sizeof(VkDrawIndexedIndirectCommand));
    if (sources.size() <= m_indirectLimit && geometry->requiredBytes + indirectBytes <= m_budget) {
      std::vector<IndirectRange> ranges;
      ranges.reserve(sources.size());
      for (size_t i = 0; i < sources.size(); ++i) {
        const auto &range = geometry->ranges[i];
        const auto box = sources[i].frustumBounds.value_or(FrustumBounds{});
        ranges.push_back({box.minimum, range.index, box.maximum, range.indices});
        geometry->frustumSources += sources[i].frustumBounds.has_value();
      }
      geometry->indirectRanges.create(m_physical, m_device, ranges.size() * sizeof(ranges.front()),
                                      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
      geometry->indirectRanges.write(ranges.data(), ranges.size() * sizeof(ranges.front()));
      geometry->residentIndices.create(m_physical, m_device, indices.size() * sizeof(uint32_t),
                                       VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
      geometry->residentIndices.write(indices.data(), indices.size() * sizeof(uint32_t));
      geometry->requiredBytes += indirectBytes;
    }
    geometry->sources.assign(sources.begin(), sources.end());
    return geometry;
  }
  bool Batch::prepare(std::span<const Source> sources, GeometryCache &cache) {
    auto clear = [&] {
      m_indexCount = m_visibleSources = 0;
      m_indicesCurrent = false;
      m_geometry.reset();
      m_uploadedTags.clear();
      m_lastVisibility.clear();
      m_lastMask.clear();
      m_tags.reset();
      m_indices.reset();
      m_visibility.reset();
      m_indirect.reset();
    };
    if (sources.empty()) {
      clear();
      m_rejected.clear();
      m_retryAt = {};
      return false;
    }
    if (sources.size() == m_rejected.size() &&
        std::equal(sources.begin(), sources.end(), m_rejected.begin(), sameGeometry)) return false;
    if (!m_geometry || !m_geometry->matches(sources)) {
      using Clock = std::chrono::steady_clock;
      if (m_retryAt != Clock::time_point{} && Clock::now() < m_retryAt) return false;
      const auto retryAfterAllocationFailure = [&] {
        clear();
        m_rejected.clear();
        m_retryAt = Clock::now() + std::chrono::seconds(1);
        return false;
      };
      try {
        auto geometry = cache.lock();
        if (!geometry || geometry->positions.device != m_device || geometry->requiredBytes > m_budget ||
            (geometry->residentIndices.handle && sources.size() > m_indirectLimit) ||
            !geometry->matches(sources))
          geometry = pack(sources);
        if (!geometry) {
          clear();
          m_rejected.assign(sources.begin(), sources.end());
          return false;
        }
        const auto vertices = geometry->positions.capacity / sizeof(Position);
        ensure(m_tags, m_physical, m_device, vertices * sizeof(uint32_t), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
        if (geometry->residentIndices.handle) {
          ensure(m_visibility, m_physical, m_device, sources.size() * sizeof(uint32_t),
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
          ensure(m_indirect, m_physical, m_device, sources.size() * sizeof(VkDrawIndexedIndirectCommand),
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, Buffer::Memory::Device);
          m_indices.reset();
        } else {
          ensure(m_indices, m_physical, m_device, geometry->allIndices.size() * sizeof(uint32_t),
                 VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
          m_visibility.reset();
          m_indirect.reset();
        }
        m_uploadedTags.assign(sources.size(), {});
        m_lastVisibility.assign(sources.size(), 0);
        m_lastMask.assign(m_visibility ? sources.size() : 0, 0);
        m_indicesCurrent = false;
        m_geometry = std::move(geometry);
        cache = m_geometry;
      } catch (VkResult error) {
        if (error != VK_ERROR_OUT_OF_HOST_MEMORY && error != VK_ERROR_OUT_OF_DEVICE_MEMORY) throw;
        return retryAfterAllocationFailure();
      } catch (const std::bad_alloc &) {
        return retryAfterAllocationFailure();
      }
      m_rejected.clear();
      m_retryAt = {};
    }
    // Each frame slot retains its own completed upload. Camera motion and
    // material tags can change independently of immutable source geometry.
    bool visibilityChanged = !m_indicesCurrent;
    bool maskChanged = m_visibility && !m_indicesCurrent;
    bool tagsChanged = false;
    auto *tags = static_cast<uint32_t *>(m_tags->mapped);
    for (size_t i = 0; i < sources.size(); ++i) {
      const auto &source = sources[i];
      const auto &range = m_geometry->ranges[i];
      // Newly built ranges have no tag until they first emit indices.
      const auto mask = m_visibility ? visibilityMask(source) : uint8_t(source.visible);
      if (mask && m_uploadedTags[i] != source.vertexTag) {
        std::fill_n(tags + range.vertex, range.vertices, source.vertexTag);
        tagsChanged = true;
      }
      visibilityChanged |= source.visible != bool(m_lastVisibility[i]);
      if (m_visibility) maskChanged |= mask != m_lastMask[i];
    }
    if (!tagsChanged && !visibilityChanged && !maskChanged) return true;
    if (tagsChanged) {
      try {
        m_tags->flush();
      } catch (...) {
        for (auto &tag : m_uploadedTags) tag.reset();
        throw;
      }
      for (size_t i = 0; i < sources.size(); ++i) {
        const auto &source = sources[i];
        if (m_visibility ? visibilityMask(source) != 0 : source.visible)
          m_uploadedTags[i] = source.vertexTag;
      }
    }
    if (visibilityChanged || maskChanged) {
      m_indicesCurrent = false;
      uint32_t visibleIndices = 0, visibleSources = 0;
      if (m_visibility) {
        auto *mask = static_cast<uint32_t *>(m_visibility->mapped);
        for (size_t i = 0; i < sources.size(); ++i) {
          if (maskChanged) mask[i] = visibilityMask(sources[i]);
          if (sources[i].visible) {
            visibleIndices += m_geometry->ranges[i].indices;
            ++visibleSources;
          }
        }
        if (maskChanged) {
          m_visibility->flush();
          for (size_t i = 0; i < sources.size(); ++i) m_lastMask[i] = uint8_t(mask[i]);
        }
      } else {
        auto *destination = static_cast<uint32_t *>(m_indices->mapped);
        // Copy contiguous visible runs without changing primitive order.
        for (size_t first = 0; first < sources.size();) {
          if (!sources[first].visible) {
            ++first;
            continue;
          }
          size_t end = first + 1;
          while (end < sources.size() && sources[end].visible) ++end;
          const uint32_t beginIndex = m_geometry->ranges[first].index;
          const auto &last = m_geometry->ranges[end - 1];
          const uint32_t count = last.index + last.indices - beginIndex;
          std::memcpy(destination + visibleIndices, m_geometry->allIndices.data() + beginIndex,
                      size_t(count) * sizeof(uint32_t));
          visibleIndices += count;
          visibleSources += uint32_t(end - first);
          first = end;
        }
        if (visibleIndices) m_indices->flush();
      }
      m_indexCount = visibleIndices;
      m_visibleSources = visibleSources;
      for (size_t i = 0; i < sources.size(); ++i) m_lastVisibility[i] = sources[i].visible;
      m_indicesCurrent = true;
    }
    return true;
  }
  const Buffer *Batch::residentPositions() const {
    return m_geometry ? &m_geometry->positions : nullptr;
  }
  const Buffer &Batch::indices() const {
    return m_indirect ? m_geometry->residentIndices : *m_indices;
  }
  const Buffer &Batch::indirectRanges() const { return m_geometry->indirectRanges; }
  uint32_t Batch::indirectCount() const {
    return m_indirect ? uint32_t(m_geometry->ranges.size()) : 0;
  }
  uint32_t Batch::frustumSources() const {
    return m_indirect ? m_geometry->frustumSources : 0;
  }
  uint64_t Batch::residentBytes() const {
    return m_geometry ? m_geometry->positions.allocationBytes + m_geometry->residentIndices.allocationBytes +
        m_geometry->indirectRanges.allocationBytes : 0;
  }
  uint64_t Batch::bytes() const {
    return residentBytes() + (m_tags ? m_tags->allocationBytes : 0) + (m_indices ? m_indices->allocationBytes : 0) +
        (m_visibility ? m_visibility->allocationBytes : 0) + (m_indirect ? m_indirect->allocationBytes : 0);
  }
} // namespace remix::forward::depth_batch
