// Adapted from Remix Plus (RemixProjGroup/dxvk-remix) at 8086a7a1528:
// src/dxvk/rtx_render/rtx_fork_sccr_shell_cpu.cpp (MIT; LICENSE-sccr.txt).
#include "scene/relief_shell.h"

#include <algorithm>
#include <functional>
#include <queue>

namespace remix::scene::shell {

  namespace {

    uint32_t tableSize(uint64_t value) {
      uint64_t size = 256;
      while (size < value && size < (uint64_t(1) << 31)) {
        size <<= 1;
      }
      return uint32_t(size);
    }

    // The five phases over one mesh (weld, fold, edges, resolve, vertices), in the order the GPU build dispatches them;
    // before the last, the closed bodies' cap and the border distances, which are ours.
    class Builder {
    public:
      Builder(const Mesh &mesh, float weldCell, const std::atomic<bool> *cancel, float bodyDepth)
          : m_mesh(mesh), m_cancel(cancel), m_weldCell(weldCell), m_bodyDepth(bodyDepth),
            m_numTriangles(mesh.triangleCount()), m_numVertices(uint32_t(mesh.positions.size())),
            m_vertexTableSize(tableSize(2 * uint64_t(m_numVertices))),
            m_edgeTableSize(tableSize(3 * uint64_t(m_numTriangles))),
            m_vertexTable(size_t(m_vertexTableSize) * kVertexSlotDwords, 0u),
            m_edgeTable(size_t(m_edgeTableSize) * kEdgeSlotDwords, 0u),
            m_output(kHeaderDwords + 3 * size_t(m_numTriangles) + 3 * size_t(m_numVertices), 0u) {
        m_output[0] = m_numTriangles;
        m_output[1] = m_numVertices;
        m_output[kHeaderFlags] = kVersion | ((weldCell > 0.0f ? kWeldGrid : 0u) << kWeldModeShift);
        m_output[3] = asUint(1.0f);
      }

      const std::vector<uint32_t> &run() {
        if (!each(m_numTriangles, [&](uint32_t t) { weld(t); }) ||
            !each(m_numTriangles, [&](uint32_t t) { fold(t); }) ||
            !each(3 * m_numTriangles, [&](uint32_t e) { insertEdge(e); }) ||
            !each(3 * m_numTriangles, [&](uint32_t e) { resolveEdge(e); }) || !capBodies() || !borderDistances() ||
            !each(m_numVertices, [&](uint32_t v) { writeVertex(v); })) {
          m_output.clear();
        }
        return m_output;
      }

    private:
      // False when cancelled on the way.
      template <class Body> bool each(uint32_t count, Body &&body) {
        for (uint32_t i = 0; i < count; ++i) {
          if (i % 4096 == 0 && m_cancel && m_cancel->load(std::memory_order_relaxed)) {
            return false;
          }
          body(i);
        }
        return true;
      }

      uint32_t loadIndex(uint32_t indexIndex) const {
        return m_mesh.indices.empty() ? indexIndex : m_mesh.indices[indexIndex];
      }

      Float3 loadPosition(uint32_t vertexIndex) const { return m_mesh.positions[vertexIndex]; }

      static uint32_t floatBits(float value) { return value == 0.0f ? 0u : asUint(value); }

      struct Key {
        uint32_t x, y, z;
      };

      static uint32_t keyWord(uint32_t bits) { return bits == 0xFFFFFFFFu ? bits : bits + 1u; }

      static Key positionKey(Float3 p) {
        return {keyWord(floatBits(p.x)), keyWord(floatBits(p.y)), keyWord(floatBits(p.z))};
      }

      static uint32_t positionSlot(Key key, uint32_t size) {
        uint32_t h = key.x * 0x9E3779B1u;
        h ^= key.y + 0x7F4A7C15u + (h << 6u) + (h >> 2u);
        h ^= key.z + 0x7F4A7C15u + (h << 6u) + (h >> 2u);
        h ^= h >> 16u;
        h *= 0x85EBCA6Bu;
        h ^= h >> 13u;
        h *= 0xC2B2AE35u;
        h ^= h >> 16u;
        return h & (size - 1u);
      }

      static uint32_t edgeSlot(uint32_t smallerId, uint32_t largerId, uint32_t size) {
        uint32_t h = smallerId * 0x9E3779B1u;
        h ^= largerId + 0x7F4A7C15u + (h << 6u) + (h >> 2u);
        h ^= h >> 15u;
        h *= 0x2C1B3C6Du;
        h ^= h >> 13u;
        return h & (size - 1u);
      }

      // InterlockedCompareExchange, one thread at a time.
      static uint32_t compareExchange(uint32_t &word, uint32_t compare, uint32_t value) {
        const uint32_t previous = word;
        if (previous == compare) {
          word = value;
        }
        return previous;
      }

      Float3 weldKey(Float3 p) const {
        if (m_weldCell > 0.0f) {
          return {std::round(p.x / m_weldCell) * m_weldCell, std::round(p.y / m_weldCell) * m_weldCell,
                  std::round(p.z / m_weldCell) * m_weldCell};
        }
        return p;
      }

      uint32_t vertexInsert(Float3 position, uint32_t claimingTriangle) {
        const Key key = positionKey(weldKey(position));
        const uint32_t start = positionSlot(key, m_vertexTableSize);
        const uint32_t probes = std::min(kMaxProbes, m_vertexTableSize);
        for (uint32_t i = 0; i < probes; ++i) {
          const uint32_t slot = (start + i) & (m_vertexTableSize - 1u);
          const size_t base = size_t(slot) * kVertexSlotDwords;
          uint32_t previous = compareExchange(m_vertexTable[base + 0], 0u, key.x);
          if (previous != 0u && previous != key.x) {
            continue;
          }
          previous = compareExchange(m_vertexTable[base + 8], 0u, key.y);
          if (previous != 0u && previous != key.y) {
            continue;
          }
          previous = compareExchange(m_vertexTable[base + 9], 0u, key.z);
          if (previous == 0u) {
            m_vertexTable[base + 6] = claimingTriangle + 1u;
            return slot;
          }
          if (previous == key.z) {
            return slot;
          }
        }
        return kInvalidSlot;
      }

      uint32_t vertexLookup(Float3 position) const {
        const Key key = positionKey(weldKey(position));
        const uint32_t start = positionSlot(key, m_vertexTableSize);
        const uint32_t probes = std::min(kMaxProbes, m_vertexTableSize);
        for (uint32_t i = 0; i < probes; ++i) {
          const uint32_t slot = (start + i) & (m_vertexTableSize - 1u);
          const size_t base = size_t(slot) * kVertexSlotDwords;
          const uint32_t stored = m_vertexTable[base + 0];
          if (stored == 0u) {
            break;
          }
          if (stored == key.x && m_vertexTable[base + 8] == key.y && m_vertexTable[base + 9] == key.z) {
            return slot;
          }
        }
        return kInvalidSlot;
      }

      bool weldedId(Float3 p, uint32_t &id, uint32_t &slot) const {
        slot = vertexLookup(p);
        id = 0;
        if (slot == kInvalidSlot) {
          return false;
        }
        id = ~m_vertexTable[size_t(slot) * kVertexSlotDwords + 1];
        return true;
      }

      Float3 slotDirection(uint32_t slot, bool &degenerate) const {
        const size_t base = size_t(slot) * kVertexSlotDwords;
        const Float3 sum{float(int32_t(m_vertexTable[base + 2])), float(int32_t(m_vertexTable[base + 3])),
                         float(int32_t(m_vertexTable[base + 4]))};
        const float sumLength = length(sum);
        degenerate = !(sumLength > kDegenerateSum * kFixedPointScale);
        if (!degenerate) {
          return {sum.x / sumLength, sum.y / sumLength, sum.z / sumLength};
        }
        Float3 direction{0, 0, 1};
        const uint32_t claiming = m_vertexTable[base + 6];
        if (claiming != 0u) {
          const uint32_t tri = claiming - 1u;
          const Float3 p0 = loadPosition(loadIndex(tri * 3 + 0));
          const Float3 p1 = loadPosition(loadIndex(tri * 3 + 1));
          const Float3 p2 = loadPosition(loadIndex(tri * 3 + 2));
          const Float3 c = cross(p1 - p0, p2 - p0);
          const float l = length(c);
          if (l > 0.0f) {
            direction = {c.x / l, c.y / l, c.z / l};
          }
        }
        return direction;
      }

      static float smallestPositiveRoot(float a, float b, float c) {
        if (a == 0.0f) {
          return b < 0.0f ? -c / b : kInfinity;
        }
        const float discriminant = b * b - 4.0f * a * c;
        if (discriminant < 0.0f) {
          return kInfinity;
        }
        const float root = std::sqrt(discriminant);
        const float q = -0.5f * (b + (b >= 0.0f ? root : -root));
        float smallest = kInfinity;
        const float first = q / a;
        if (first > 0.0f) {
          smallest = first;
        }
        if (q != 0.0f) {
          const float second = c / q;
          if (second > 0.0f && second < smallest) {
            smallest = second;
          }
        }
        return smallest;
      }

      void fold(uint32_t tri) {
        Float3 p[3];
        Float3 n[3];
        uint32_t slots[3];
        for (uint32_t k = 0; k < 3; ++k) {
          p[k] = loadPosition(loadIndex(tri * 3 + k));
          slots[k] = vertexLookup(p[k]);
          if (slots[k] == kInvalidSlot) {
            return;
          }
          bool degenerate;
          n[k] = slotDirection(slots[k], degenerate);
        }
        const Float3 e1 = p[1] - p[0];
        const Float3 e2 = p[2] - p[0];
        const Float3 normal = cross(e1, e2);
        const float normalLength = length(normal);
        if (!(normalLength > 0.0f)) {
          return;
        }
        const Float3 g1 = n[1] - n[0];
        const Float3 g2 = n[2] - n[0];
        const Float3 linear = cross(e1, g2) + cross(g1, e2);
        const Float3 quadratic = cross(g1, g2);
        float againstRoot = kInfinity;
        float alongRoot = kInfinity;
        for (uint32_t k = 0; k < 3; ++k) {
          const float a = dot(n[k], normal);
          if (!(a > kFoldMinCosine * normalLength)) {
            return;
          }
          const float b = dot(n[k], linear);
          const float c = dot(n[k], quadratic);
          againstRoot = std::min(againstRoot, smallestPositiveRoot(c, -b, kFoldMargin * a));
          alongRoot = std::min(alongRoot, smallestPositiveRoot(c, b, kFoldMargin * a));
        }
        const bool againstFinite = againstRoot < kInfinity;
        const bool alongFinite = alongRoot < kInfinity;
        if (!againstFinite && !alongFinite) {
          return;
        }
        m_output[kHeaderFlags] |= kFlagFoldsClamped;
        for (uint32_t k = 0; k < 3; ++k) {
          const size_t base = size_t(slots[k]) * kVertexSlotDwords;
          if (againstFinite) {
            m_vertexTable[base + 5] = std::max(m_vertexTable[base + 5], ~asUint(againstRoot));
          }
          if (alongFinite) {
            m_vertexTable[base + 7] = std::max(m_vertexTable[base + 7], ~asUint(alongRoot));
          }
        }
      }

      static float cornerAngle(Float3 a, Float3 b) {
        const float lengths = std::sqrt(dot(a, a) * dot(b, b));
        if (!(lengths > 0.0f)) {
          return 0.0f;
        }
        return std::acos(std::clamp(dot(a, b) / lengths, -1.0f, 1.0f));
      }

      void weld(uint32_t tri) {
        uint32_t vertexIndices[3];
        Float3 p[3];
        for (uint32_t k = 0; k < 3; ++k) {
          vertexIndices[k] = loadIndex(tri * 3 + k);
          p[k] = loadPosition(vertexIndices[k]);
        }
        const Float3 faceCross = cross(p[1] - p[0], p[2] - p[0]);
        const float faceLength = length(faceCross);
        const Float3 faceNormal =
            faceLength > 0.0f ? Float3{faceCross.x / faceLength, faceCross.y / faceLength, faceCross.z / faceLength}
                              : Float3{0, 0, 0};
        for (uint32_t k = 0; k < 3; ++k) {
          const uint32_t slot = vertexInsert(p[k], tri);
          if (slot == kInvalidSlot) {
            m_output[kHeaderFlags] |= kFlagWeldOverflow;
            continue;
          }
          const size_t base = size_t(slot) * kVertexSlotDwords;
          m_vertexTable[base + 1] = std::max(m_vertexTable[base + 1], ~vertexIndices[k]);
          const Float3 toNext = p[(k + 1) % 3] - p[k];
          const Float3 toPrevious = p[(k + 2) % 3] - p[k];
          if (faceLength > 0.0f) {
            const float weight = cornerAngle(toNext, toPrevious) / kPi * kFixedPointScale;
            m_vertexTable[base + 2] += uint32_t(int32_t(faceNormal.x * weight));
            m_vertexTable[base + 3] += uint32_t(int32_t(faceNormal.y * weight));
            m_vertexTable[base + 4] += uint32_t(int32_t(faceNormal.z * weight));
          }
        }
      }

      bool edgeKey(uint32_t tri, uint32_t slot, uint32_t &smallerId, uint32_t &largerId, uint32_t &direction,
                   uint32_t &fromSlot, uint32_t &toSlot) const {
        const uint32_t fromIndex = loadIndex(tri * 3 + (slot + 1) % 3);
        const uint32_t toIndex = loadIndex(tri * 3 + (slot + 2) % 3);
        uint32_t fromId;
        uint32_t toId;
        smallerId = largerId = direction = 0;
        if (!weldedId(loadPosition(fromIndex), fromId, fromSlot) || !weldedId(loadPosition(toIndex), toId, toSlot) ||
            fromId == toId) {
          return false;
        }
        smallerId = std::min(fromId, toId);
        largerId = std::max(fromId, toId);
        direction = fromId < toId ? 0u : 1u;
        return true;
      }

      void insertEdge(uint32_t edge) {
        uint32_t smallerId, largerId, direction, fromSlot, toSlot;
        if (!edgeKey(edge / 3, edge % 3, smallerId, largerId, direction, fromSlot, toSlot)) {
          return;
        }
        const uint32_t side = ((edge << 1u) | direction) + 1u;
        const uint32_t start = edgeSlot(smallerId, largerId, m_edgeTableSize);
        const uint32_t probes = std::min(kMaxProbes, m_edgeTableSize);
        for (uint32_t i = 0; i < probes; ++i) {
          const size_t base = size_t((start + i) & (m_edgeTableSize - 1u)) * kEdgeSlotDwords;
          uint32_t previous = compareExchange(m_edgeTable[base + 0], 0u, smallerId + 1u);
          if (previous != 0u && previous != smallerId + 1u) {
            continue;
          }
          previous = compareExchange(m_edgeTable[base + 1], 0u, largerId + 1u);
          if (previous != 0u && previous != largerId + 1u) {
            continue;
          }
          if (compareExchange(m_edgeTable[base + 2], 0u, side) == 0u) {
            return;
          }
          if (compareExchange(m_edgeTable[base + 3], 0u, side) == 0u) {
            return;
          }
          m_edgeTable[base + 4] |= 1u;
          return;
        }
        m_output[kHeaderFlags] |= kFlagWeldOverflow;
      }

      void resolveEdge(uint32_t edge) {
        uint32_t smallerId, largerId, direction, fromSlot, toSlot;
        uint32_t neighbour = kNeighbourNone;
        uint32_t boundaryFlags = kFlagHasBoundary;
        if (edgeKey(edge / 3, edge % 3, smallerId, largerId, direction, fromSlot, toSlot)) {
          const uint32_t side = ((edge << 1u) | direction) + 1u;
          const uint32_t start = edgeSlot(smallerId, largerId, m_edgeTableSize);
          const uint32_t probes = std::min(kMaxProbes, m_edgeTableSize);
          for (uint32_t i = 0; i < probes; ++i) {
            const size_t base = size_t((start + i) & (m_edgeTableSize - 1u)) * kEdgeSlotDwords;
            const uint32_t storedSmaller = m_edgeTable[base + 0];
            if (storedSmaller == 0u) {
              break;
            }
            if (storedSmaller != smallerId + 1u || m_edgeTable[base + 1] != largerId + 1u) {
              continue;
            }
            if ((m_edgeTable[base + 4] & 1u) != 0u) {
              boundaryFlags |= kFlagNonManifold;
              neighbour = kNeighbourNonManifold;
              break;
            }
            const uint32_t firstSide = m_edgeTable[base + 2];
            const uint32_t otherSide = firstSide == side ? m_edgeTable[base + 3] : firstSide;
            if (otherSide == 0u || otherSide == side) {
              break;
            }
            const uint32_t otherPacked = otherSide - 1u;
            if ((otherPacked & 1u) == direction) {
              boundaryFlags |= kFlagFlippedWinding;
              neighbour = kNeighbourFlipped;
              break;
            }
            bool fromDegenerate;
            bool toDegenerate;
            slotDirection(fromSlot, fromDegenerate);
            slotDirection(toSlot, toDegenerate);
            if (fromDegenerate || toDegenerate) {
              neighbour = kNeighbourDegenerate;
              break;
            }
            const uint32_t otherEdge = otherPacked >> 1u;
            neighbour = (otherEdge / 3u) | ((otherEdge % 3u) << kNeighbourSlotShift);
            break;
          }
        }
        if (isBoundary(neighbour)) {
          m_output[kHeaderFlags] |= boundaryFlags;
        }
        m_output[kHeaderDwords + edge] = neighbour;
      }

      // The depth cap of closed bodies (kBodyDepth). The fold limit is each corner's own and only keeps a prism from
      // turning over: relief as deep as a stone is thick passes it, and sinks the stone's outline and edges out of
      // their places. One cap for the whole body leaves no step on it. (Remix Plus has none.) False when cancelled.
      bool capBodies() {
        if (!(m_bodyDepth > 0.0f)) {
          return true;
        }
        std::vector<uint8_t> seen(m_numTriangles, 0u);
        std::vector<uint32_t> body;
        uint32_t steps = 0;
        for (uint32_t start = 0; start < m_numTriangles; ++start) {
          if (seen[start]) {
            continue;
          }
          // The triangles joined to this one, by the neighbour words.
          body.assign(1, start);
          seen[start] = 1u;
          // Doubles relative to the first corner; the volume is taken about the corners' mean below.
          const Float3 origin = loadPosition(loadIndex(3 * start));
          double area = 0, volume = 0, sum[3] = {}, mean[3] = {};
          for (size_t i = 0; i < body.size(); ++i) {
            if (steps++ % 4096 == 0 && m_cancel && m_cancel->load(std::memory_order_relaxed)) {
              return false;
            }
            const uint32_t t = body[i];
            Float3 p[3];
            for (uint32_t k = 0; k < 3; ++k) {
              p[k] = loadPosition(loadIndex(3 * t + k)) - origin;
              const uint32_t word = m_output[kHeaderDwords + 3 * size_t(t) + k];
              if (!isBoundary(word) && !seen[word & kNeighbourTriangleMask]) {
                seen[word & kNeighbourTriangleMask] = 1u;
                body.push_back(word & kNeighbourTriangleMask);
              }
            }
            const Float3 n = cross(p[1] - p[0], p[2] - p[0]);
            area += 0.5 * length(n);
            volume += double(dot(p[0], n)) / 6;
            const double vector[3] = {0.5 * n.x, 0.5 * n.y, 0.5 * n.z};
            const double corners[3] = {double(p[0].x) + p[1].x + p[2].x, double(p[0].y) + p[1].y + p[2].y,
                                       double(p[0].z) + p[1].z + p[2].z};
            for (int k = 0; k < 3; ++k) {
              sum[k] += vector[k];
              mean[k] += corners[k];
            }
          }
          const double open = std::sqrt(sum[0] * sum[0] + sum[1] * sum[1] + sum[2] * sum[2]);
          if (!(area > 0) || !(open <= kBodyOpen * area)) {
            continue;
          }
          for (int k = 0; k < 3; ++k) {
            volume -= mean[k] / (3.0 * double(body.size())) * sum[k] / 3;
          }
          const double size = 3 * std::fabs(volume) / area;
          // (Without a volume it is a sheet with two sides, not a body.)
          if (!(size > 1e-3 * std::sqrt(area))) {
            continue;
          }
          const uint32_t limit = ~asUint(float(m_bodyDepth * size));
          for (const uint32_t t : body) {
            for (uint32_t k = 0; k < 3; ++k) {
              const uint32_t slot = vertexLookup(loadPosition(loadIndex(3 * t + k)));
              if (slot != kInvalidSlot) {
                const size_t base = size_t(slot) * kVertexSlotDwords;
                m_vertexTable[base + 5] = std::max(m_vertexTable[base + 5], limit);
                m_vertexTable[base + 7] = std::max(m_vertexTable[base + 7], limit);
              }
            }
          }
        }
        return true;
      }

      // The distance of a triangle's corner c from the border where those of its corners a and b are known: a straight
      // front over the triangle, or along one of its sides. borderEdge: a to b is a boundary edge itself.
      static float distanceAcross(Float3 c, Float3 a, float distanceA, Float3 b, float distanceB, bool borderEdge) {
        const Float3 ab = b - a;
        const Float3 ac = c - a;
        const float side = length(ab);
        const float shortest = std::min(distanceA + length(ac), distanceB + length(c - b));
        // (Two corners on the border without an edge of it between them say nothing about the middle.)
        if (!(side > 0.0f) || !std::isfinite(distanceA + distanceB) || (!borderEdge && distanceA + distanceB <= 0.0f)) {
          return shortest;
        }
        const float along = dot(ac, ab) / side;
        const float height = std::sqrt(std::max(dot(ac, ac) - along * along, 0.0f));
        const float slope = (distanceB - distanceA) / side;
        if (!(std::fabs(slope) < 1.0f)) {
          return shortest;
        }
        // The front's way to c crosses a to b here.
        const float rise = std::sqrt(1.0f - slope * slope);
        const float from = along - height * slope / rise;
        return from >= 0.0f && from <= side ? std::min(shortest, distanceA + slope * along + rise * height) : shortest;
      }

      // How far each welded vertex lies from the mesh's nearest boundary edge, along its triangles: outward from the
      // border, nearest vertex first. False when cancelled on the way.
      bool borderDistances() {
        m_borderDistance.assign(m_numVertices, kInfinity);
        if ((m_output[kHeaderFlags] & kFlagHasBoundary) == 0u) {
          return true;
        }
        // Each corner's welded id, and the corners at each id.
        std::vector<uint32_t> ids(3 * size_t(m_numTriangles));
        std::vector<uint32_t> first(size_t(m_numVertices) + 1, 0u);
        if (!each(3 * m_numTriangles, [&](uint32_t corner) {
              uint32_t slot;
              if (!weldedId(loadPosition(loadIndex(corner)), ids[corner], slot)) {
                ids[corner] = kInvalidSlot;
              } else {
                ++first[ids[corner] + 1];
              }
            })) {
          return false;
        }
        for (uint32_t v = 0; v < m_numVertices; ++v) {
          first[v + 1] += first[v];
        }
        std::vector<uint32_t> corners(first[m_numVertices]);
        {
          std::vector<uint32_t> next(first.begin(), first.end() - 1);
          for (uint32_t corner = 0; corner < ids.size(); ++corner) {
            if (ids[corner] != kInvalidSlot) {
              corners[next[ids[corner]]++] = corner;
            }
          }
        }
        using Item = std::pair<float, uint32_t>;
        std::priority_queue<Item, std::vector<Item>, std::greater<Item>> queue;
        for (uint32_t edge = 0; edge < ids.size(); ++edge) {
          if (isBoundary(m_output[kHeaderDwords + edge])) {
            for (const uint32_t k : {(edge % 3 + 1) % 3, (edge % 3 + 2) % 3}) {
              const uint32_t id = ids[edge / 3 * 3 + k];
              if (id != kInvalidSlot && m_borderDistance[id] != 0.0f) {
                m_borderDistance[id] = 0.0f;
                queue.push({0.0f, id});
              }
            }
          }
        }
        for (uint32_t step = 0; !queue.empty(); ++step) {
          if (step % 4096 == 0 && m_cancel && m_cancel->load(std::memory_order_relaxed)) {
            return false;
          }
          const auto [distance, id] = queue.top();
          queue.pop();
          if (distance > m_borderDistance[id]) {
            continue;
          }
          for (uint32_t i = first[id]; i < first[id + 1]; ++i) {
            const uint32_t t = corners[i] / 3, k = corners[i] % 3;
            for (const uint32_t c : {(k + 1) % 3, (k + 2) % 3}) {
              const uint32_t other = 3 - k - c, target = ids[3 * t + c], otherId = ids[3 * t + other];
              if (target == kInvalidSlot || otherId == kInvalidSlot || !(m_borderDistance[target] > distance)) {
                continue;
              }
              const float reached =
                  distanceAcross(loadPosition(loadIndex(3 * t + c)), loadPosition(loadIndex(3 * t + k)), distance,
                                 loadPosition(loadIndex(3 * t + other)), m_borderDistance[otherId],
                                 isBoundary(m_output[kHeaderDwords + 3 * t + c]));
              // (A gain under a thousandth is not carried on.)
              if (reached < m_borderDistance[target] * 0.999f) {
                m_borderDistance[target] = reached;
                queue.push({reached, target});
              }
            }
          }
        }
        return true;
      }

      static uint32_t encodeDirection(Float3 d) {
        const float l1 = std::max(std::fabs(d.x) + std::fabs(d.y) + std::fabs(d.z), 1e-20f);
        const Float3 n{d.x / l1, d.y / l1, d.z / l1};
        float ox = n.x;
        float oy = n.y;
        if (n.z < 0.0f) {
          ox = (1.0f - std::fabs(n.y)) * (n.x >= 0.0f ? 1.0f : -1.0f);
          oy = (1.0f - std::fabs(n.x)) * (n.y >= 0.0f ? 1.0f : -1.0f);
        }
        const int32_t qx = int32_t(std::round(std::clamp(ox, -1.0f, 1.0f) * 32767.0f));
        const int32_t qy = int32_t(std::round(std::clamp(oy, -1.0f, 1.0f) * 32767.0f));
        return (uint32_t(qx) & 0xFFFFu) | ((uint32_t(qy) & 0xFFFFu) << 16u);
      }

      void writeVertex(uint32_t vertex) {
        const size_t outputBase = kHeaderDwords + 3 * size_t(m_numTriangles) + 2 * size_t(vertex);
        const size_t borderOutput = kHeaderDwords + 3 * size_t(m_numTriangles) + 2 * size_t(m_numVertices) + vertex;
        const uint32_t slot = vertexLookup(loadPosition(vertex));
        if (slot == kInvalidSlot) {
          m_output[outputBase] = 0u;
          m_output[outputBase + 1] = kVertexFlagUnwelded;
          m_output[borderOutput] = asUint(0.0f);
          m_depthLimits.resize(m_numVertices, {0.0f, 0.0f});
          return;
        }
        const size_t base = size_t(slot) * kVertexSlotDwords;
        const uint32_t id = ~m_vertexTable[base + 1];
        m_output[borderOutput] = asUint(m_borderDistance[id]);
        uint32_t flags = id == vertex ? kVertexFlagCanonical : 0u;
        bool degenerate;
        const Float3 direction = slotDirection(slot, degenerate);
        if (degenerate) {
          flags |= kVertexFlagDegenerate;
          m_output[kHeaderFlags] |= kFlagDegenerateDirections;
        }
        const uint32_t againstBits = m_vertexTable[base + 5];
        const uint32_t alongBits = m_vertexTable[base + 7];
        const float againstLimit = againstBits != 0u ? std::min(asFloat(~againstBits), kNoLimit) : kNoLimit;
        const float alongLimit = alongBits != 0u ? std::min(asFloat(~alongBits), kNoLimit) : kNoLimit;
        m_output[outputBase] = encodeDirection(direction);
        m_depthLimits.resize(m_numVertices, {0.0f, 0.0f});
        m_depthLimits[vertex] = {againstLimit, alongLimit};
        // As the shader: the limit against the direction as a half float in the low bits, the one along it as a half
        // float's bits 3-14 (rounded down) in bits 20-31.
        const uint32_t alongPacked = (uint32_t(f32tof16(alongLimit)) >> 3u) & kVertexOutwardLimitMask;
        m_output[outputBase + 1] =
            (uint32_t(f32tof16(againstLimit)) & kVertexLimitMask) | flags | (alongPacked << kVertexOutwardLimitShift);
      }

      const Mesh &m_mesh;
      const std::atomic<bool> *const m_cancel;
      const float m_weldCell;
      const float m_bodyDepth;
      const uint32_t m_numTriangles;
      const uint32_t m_numVertices;
      const uint32_t m_vertexTableSize;
      const uint32_t m_edgeTableSize;
      std::vector<uint32_t> m_vertexTable;
      std::vector<uint32_t> m_edgeTable;
      std::vector<uint32_t> m_output;
      std::vector<float> m_borderDistance; // per welded id

    public:
      // Per vertex: the fold limits against and along the welded direction (before the half-float conversion).
      std::vector<std::pair<float, float>> m_depthLimits;
    };

  } // namespace

  Float3 decodeDirection(uint32_t packed) {
    const int32_t qx = int32_t(packed << 16) >> 16;
    const int32_t qy = int32_t(packed) >> 16;
    float x = std::max(float(qx) / 32767.0f, -1.0f);
    float y = std::max(float(qy) / 32767.0f, -1.0f);
    float z = 1.0f - std::fabs(x) - std::fabs(y);
    const float fold = std::max(-z, 0.0f);
    x += x >= 0.0f ? -fold : fold;
    y += y >= 0.0f ? -fold : fold;
    const float l = std::sqrt(x * x + y * y + z * z);
    return {x / l, y / l, z / l};
  }

  uint16_t f32tof16(float value) {
    const uint32_t bits = asUint(value);
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const uint32_t magnitude = bits & 0x7FFFFFFFu;
    if (magnitude >= 0x7F800000u) {
      return uint16_t(sign | 0x7C00u | (magnitude > 0x7F800000u ? 0x200u : 0u));
    }
    if (magnitude >= 0x477FF000u) { // rounds to above the largest half float
      return uint16_t(sign | 0x7C00u);
    }
    if (magnitude < 0x38800000u) { // subnormal half (or zero)
      if (magnitude < 0x33000000u) {
        return uint16_t(sign);
      }
      const uint32_t exponent = magnitude >> 23;
      const uint32_t mantissa = (magnitude & 0x7FFFFFu) | 0x800000u;
      const uint32_t shift = 126u - exponent; // 14 + (113 - exponent - 1) + 1
      const uint32_t half = mantissa >> shift;
      const uint32_t rest = mantissa & ((1u << shift) - 1u);
      const uint32_t halfway = 1u << (shift - 1u);
      const uint32_t rounded = half + ((rest > halfway || (rest == halfway && (half & 1u) != 0u)) ? 1u : 0u);
      return uint16_t(sign | rounded);
    }
    const uint32_t rebased = magnitude - 0x38000000u; // exponent 127 -> 15
    const uint32_t half = rebased >> 13;
    const uint32_t rest = rebased & 0x1FFFu;
    const uint32_t rounded = half + ((rest > 0x1000u || (rest == 0x1000u && (half & 1u) != 0u)) ? 1u : 0u);
    return uint16_t(sign | rounded);
  }

  float f16tof32(uint16_t bits) {
    const uint32_t sign = uint32_t(bits & 0x8000u) << 16;
    const uint32_t exponent = (bits >> 10) & 0x1Fu;
    uint32_t mantissa = bits & 0x3FFu;
    if (exponent == 0x1Fu) {
      return asFloat(sign | 0x7F800000u | (mantissa << 13));
    }
    if (exponent == 0u) {
      if (mantissa == 0u) {
        return asFloat(sign);
      }
      // Subnormal: normalise.
      uint32_t e = 113u;
      while ((mantissa & 0x400u) == 0u) {
        mantissa <<= 1;
        --e;
      }
      return asFloat(sign | (e << 23) | ((mantissa & 0x3FFu) << 13));
    }
    return asFloat(sign | ((exponent + 112u) << 23) | (mantissa << 13));
  }

  Result build(const Mesh &mesh, float weldCell, const std::atomic<bool> *cancel, float bodyDepth) {
    Builder builder(mesh, weldCell, cancel, bodyDepth);
    Result result;
    result.data = builder.run();
    result.depthLimits = builder.m_depthLimits;
    result.triangles = mesh.triangleCount();
    result.vertices = uint32_t(mesh.positions.size());
    return result;
  }

  float weldCell(const Mesh &mesh, float epsilon) {
    if (!(epsilon > 0.0f) || mesh.positions.empty()) {
      return 0.0f;
    }
    Float3 low = mesh.positions[0], high = low;
    for (const Float3 &p : mesh.positions) {
      low = {std::min(low.x, p.x), std::min(low.y, p.y), std::min(low.z, p.z)};
      high = {std::max(high.x, p.x), std::max(high.y, p.y), std::max(high.z, p.z)};
    }
    const float diagonal = length(high - low);
    return std::isfinite(diagonal) && diagonal > 0.0f ? epsilon * diagonal : 0.0f;
  }

  bool supported(const Mesh &mesh) {
    const uint32_t triangles = mesh.triangleCount();
    if (triangles == 0 || triangles >= kNeighbourTriangleMask || mesh.positions.empty() ||
        mesh.positions.size() >= size_t(kNeighbourTriangleMask)) {
      return false;
    }
    const size_t vertices = mesh.positions.size();
    return std::all_of(mesh.indices.begin(), mesh.indices.end(), [&](uint32_t i) { return i < vertices; });
  }

  namespace {
    // 64-bit FNV-1a over 8-byte words, then a final mix: a content key, not a security hash.
    uint64_t hashWords(const void *data, size_t bytes, uint64_t seed) {
      const auto *p = static_cast<const unsigned char *>(data);
      uint64_t h = seed;
      size_t i = 0;
      for (; i + 8 <= bytes; i += 8) {
        uint64_t word;
        std::memcpy(&word, p + i, 8);
        h = (h ^ word) * 0x100000001B3ull;
        h ^= h >> 29;
      }
      for (; i < bytes; ++i) {
        h = (h ^ p[i]) * 0x100000001B3ull;
      }
      h ^= h >> 33;
      h *= 0xFF51AFD7ED558CCDull;
      h ^= h >> 33;
      return h;
    }
  } // namespace

  size_t KeyHash::operator()(const Key &key) const {
    uint64_t h = key.positions;
    h ^= key.indices + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    h ^= ((uint64_t(key.vertices) << 32) | key.triangles) + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    h ^= uint64_t(asUint(key.weldEpsilon)) + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    return size_t(h);
  }

  Key keyOf(const Mesh &mesh, float weldEpsilon) {
    Key key;
    key.positions = hashWords(mesh.positions.data(), mesh.positions.size() * sizeof(Float3), 0xCBF29CE484222325ull);
    key.indices = hashWords(mesh.indices.data(), mesh.indices.size() * sizeof(uint32_t), 0x84222325CBF29CE4ull);
    key.vertices = uint32_t(mesh.positions.size());
    key.triangles = mesh.triangleCount();
    key.weldEpsilon = weldEpsilon;
    return key;
  }

  std::shared_ptr<Cache::Entry> Cache::find(const Key &key, uint64_t frame) {
    const auto found = m_entries.find(key);
    if (found == m_entries.end()) {
      return nullptr;
    }
    found->second->lastUse = frame;
    return found->second;
  }

  size_t Cache::room() const {
    size_t held = 0;
    for (const auto &[key, entry] : m_entries)
      if (entry.use_count() > 1)
        held += entry->bytes;
    return m_maxBytes - std::min(m_maxBytes, held);
  }

  bool Cache::reserve(size_t bytes, std::vector<std::shared_ptr<void>> &released, std::vector<Key> *evicted) {
    if (m_bytes + bytes <= m_maxBytes) {
      return true;
    }
    std::vector<decltype(m_entries)::iterator> unused;
    for (auto it = m_entries.begin(); it != m_entries.end(); ++it) {
      if (it->second.use_count() == 1) {
        unused.push_back(it);
      }
    }
    std::sort(unused.begin(), unused.end(),
              [](const auto &a, const auto &b) { return a->second->lastUse < b->second->lastUse; });
    for (const auto &it : unused) {
      if (m_bytes + bytes <= m_maxBytes) {
        break;
      }
      m_bytes -= std::min(m_bytes, it->second->bytes);
      released.push_back(std::move(it->second->payload));
      if (evicted)
        evicted->push_back(it->first);
      m_entries.erase(it);
    }
    return m_bytes + bytes <= m_maxBytes;
  }

  std::shared_ptr<Cache::Entry> Cache::insert(const Key &key, std::shared_ptr<void> payload, uint64_t address,
                                              size_t bytes, uint64_t frame) {
    auto entry = std::make_shared<Entry>();
    entry->payload = std::move(payload);
    entry->address = address;
    entry->bytes = bytes;
    entry->lastUse = frame;
    auto &slot = m_entries[key];
    if (slot) {
      m_bytes -= std::min(m_bytes, slot->bytes);
    }
    slot = entry;
    m_bytes += bytes;
    return entry;
  }

  void Cache::clear(std::vector<std::shared_ptr<void>> &released) {
    for (auto &[key, entry] : m_entries) {
      released.push_back(std::move(entry->payload));
    }
    m_entries.clear();
    m_bytes = 0;
  }

  Cache::Statistics Cache::statistics() const {
    Statistics s;
    s.cached = uint32_t(m_entries.size());
    s.bytes = m_bytes;
    return s;
  }

} // namespace remix::scene::shell
