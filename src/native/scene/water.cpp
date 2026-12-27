#include "scene/water.h"
#include "scene/blood.h"
#include "scene/resources.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace remix::scene {
  namespace {
    constexpr float reachMeters = 100;
    constexpr uint32_t findEvery = 32; // updates
    void axes(uint32_t up, uint32_t (&out)[2]) {
      out[0] = up == 0 ? 1 : 0;
      out[1] = up == 2 ? 1 : 2;
    }
    void mix(uint64_t &hash, float value) {
      uint32_t bits;
      std::memcpy(&bits, &value, 4);
      hash = (hash ^ bits) * 0x100000001b3ull;
      hash ^= hash >> 29;
    }
  } // namespace

  bool waterMaterial(const Material &m) {
    return m.transmission && m.transmittanceDistance > 0 && m.thinWallThickness == 0 && m.normalEncoding == 5;
  }

  void WaterBodies::find(const NativeResources &resources, uint32_t up) {
    m_groups.clear();
    uint32_t flat[2];
    axes(up, flat);
    size_t total = 0;
    const auto add = [&](const Draw &draw) {
      if (draw.water || !draw.material || !draw.surface || !draw.traced() || !waterMaterial(*draw.material))
        return;
      const auto &m = draw.model;
      const auto &s = *draw.surface;
      std::vector<size_t> met; // groups given a box for this surface
      for (size_t t = 0; t + 2 < s.indices.size(); t += 3) {
        float p[3][3];
        for (int c = 0; c < 3; ++c) {
          const auto &v = s.vertices[s.indices[t + c]].position;
          for (int a = 0; a < 3; ++a)
            p[c][a] = m[a] * v[0] + m[4 + a] * v[1] + m[8 + a] * v[2] + m[12 + a];
        }
        const float height = p[0][up];
        if (std::fabs(p[1][up] - height) > .1f || std::fabs(p[2][up] - height) > .1f)
          continue; // a fall's side: no surface that holds waves
        size_t g = 0;
        while (g < m_groups.size() &&
               (m_groups[g].material != draw.material.get() || std::fabs(m_groups[g].height - height) > .1f))
          ++g;
        if (g == m_groups.size()) {
          if (m_groups.size() >= 256)
            return;
          m_groups.emplace_back();
          m_groups[g].material = draw.material.get();
          m_groups[g].draw = draw;
          m_groups[g].height = height;
          m_groups[g].hash = 0xcbf29ce484222325ull;
          mix(m_groups[g].hash, height);
        }
        auto &group = m_groups[g];
        if (++total > 200000)
          return;
        if (std::find(met.begin(), met.end(), g) == met.end()) {
          met.push_back(g);
          group.boxes.push_back({p[0][flat[0]], p[0][flat[1]], p[0][flat[0]], p[0][flat[1]]});
        }
        auto &box = group.boxes.back();
        std::array<float, 6> places;
        for (int c = 0; c < 3; ++c)
          for (int a = 0; a < 2; ++a) {
            const float at = places[c * 2 + a] = p[c][flat[a]];
            box[a] = std::min(box[a], at);
            box[2 + a] = std::max(box[2 + a], at);
            mix(group.hash, at);
          }
        group.triangles.push_back(places);
        // The mapping: from the group's largest triangle.
        const auto area = [](const std::array<float, 6> &q) {
          return std::fabs((q[2] - q[0]) * (q[5] - q[1]) - (q[4] - q[0]) * (q[3] - q[1]));
        };
        if (group.triangles.size() == 1 || area(places) > area(group.triangles[0])) {
          std::swap(group.triangles.front(), group.triangles.back());
          group.draw = draw;
          group.draw.firstIndex = uint32_t(t); // (where: cover reads its vertices)
        }
      }
    };
    for (const auto &draw : resources.draws())
      add(draw);
    if (resources.staticDrawn())
      resources.forEachStatic([&](const RetainedInstance &entry) {
        for (const auto &draw : entry.records)
          add(draw);
      });
    auto sheets = std::make_shared<Sheets>();
    sheets->up = up;
    for (const auto &group : m_groups)
      sheets->all.push_back({group.height, group.triangles});
    std::lock_guard lock(m_sheetLock);
    m_sheets = std::move(sheets);
  }

  bool WaterBodies::surfaceOver(const float p[3], float deep, float &height) const {
    std::shared_ptr<const Sheets> sheets;
    {
      std::lock_guard lock(m_sheetLock);
      sheets = m_sheets;
    }
    if (!sheets)
      return false;
    uint32_t flat[2];
    axes(sheets->up, flat);
    const float x = p[flat[0]], y = p[flat[1]], z = p[sheets->up];
    bool found = false;
    for (const auto &sheet : sheets->all) {
      if (sheet.height <= z || sheet.height > z + deep || (found && sheet.height > height))
        continue;
      for (const auto &t : sheet.triangles) {
        const auto side = [&](int a, int b) {
          return (t[b * 2] - t[a * 2]) * (y - t[a * 2 + 1]) - (t[b * 2 + 1] - t[a * 2 + 1]) * (x - t[a * 2]);
        };
        const float s0 = side(0, 1), s1 = side(1, 2), s2 = side(2, 0);
        if ((s0 >= 0 && s1 >= 0 && s2 >= 0) || (s0 <= 0 && s1 <= 0 && s2 <= 0)) {
          found = true;
          height = sheet.height;
          break;
        }
      }
    }
    return found;
  }

  void WaterBodies::cover(const Group &group, float metersPerUnit, WaterBody &body) {
    // Texture coordinates: u = a x + b y + c through the largest triangle.
    const auto &q = group.triangles.front();
    const auto &s = *group.draw.surface;
    const float x1 = q[2] - q[0], y1 = q[3] - q[1], x2 = q[4] - q[0], y2 = q[5] - q[1];
    const float det = x1 * y2 - x2 * y1;
    for (int i = 0; i < 2 && std::fabs(det) > 1e-9f; ++i) {
      float t[3];
      for (int c = 0; c < 3; ++c)
        t[c] = s.vertices[s.indices[group.draw.firstIndex + c]].uv[i];
      const float a = ((t[1] - t[0]) * y2 - (t[2] - t[0]) * y1) / det;
      const float b = ((t[2] - t[0]) * x1 - (t[1] - t[0]) * x2) / det;
      body.uv[i][0] = a, body.uv[i][1] = b, body.uv[i][2] = t[0] - a * q[0] - b * q[1];
    }
    float low[2] = {1e30f, 1e30f}, high[2] = {-1e30f, -1e30f};
    for (const auto &box : group.boxes)
      for (int a = 0; a < 2; ++a) {
        low[a] = std::min(low[a], box[a]);
        high[a] = std::max(high[a], box[2 + a]);
      }
    constexpr int side = int(waterMaskSide);
    const float cell =
        std::max({.16f / metersPerUnit, (high[0] - low[0]) / (side - 2), (high[1] - low[1]) / (side - 2)});
    body.maskCell = cell;
    for (int a = 0; a < 2; ++a)
      body.maskOrigin[a] = low[a] - cell * .5f;
    // The corners and centres of the cells that lie in some triangle; a cell
    // with all five is covered (what is narrower than that is let go).
    constexpr int points = side * 2 + 1;
    std::vector<uint8_t> inside(size_t(points) * points);
    const float step = cell * .5f, slack = cell * 1e-3f;
    for (const auto &t : group.triangles) {
      int from[2], to[2];
      for (int a = 0; a < 2; ++a) {
        from[a] =
            std::max(int(std::ceil((std::min({t[a], t[2 + a], t[4 + a]}) - slack - body.maskOrigin[a]) / step)), 0);
        to[a] = std::min(int(std::floor((std::max({t[a], t[2 + a], t[4 + a]}) + slack - body.maskOrigin[a]) / step)),
                         points - 1);
      }
      float edge[3][3];
      const float turn = (t[2] - t[0]) * (t[5] - t[1]) - (t[4] - t[0]) * (t[3] - t[1]) < 0 ? -1.f : 1.f;
      for (int e = 0; e < 3; ++e) {
        const float *a = &t[e * 2], *b = &t[(e + 1) % 3 * 2];
        const float nx = (a[1] - b[1]) * turn, ny = (b[0] - a[0]) * turn;
        const float length = std::max(std::hypot(nx, ny), 1e-12f);
        edge[e][0] = nx / length, edge[e][1] = ny / length;
        edge[e][2] = -(edge[e][0] * a[0] + edge[e][1] * a[1]) + slack;
      }
      for (int y = from[1]; y <= to[1]; ++y)
        for (int x = from[0]; x <= to[0]; ++x) {
          const float px = body.maskOrigin[0] + x * step, py = body.maskOrigin[1] + y * step;
          if (edge[0][0] * px + edge[0][1] * py + edge[0][2] >= 0 &&
              edge[1][0] * px + edge[1][1] * py + edge[1][2] >= 0 &&
              edge[2][0] * px + edge[2][1] * py + edge[2][2] >= 0)
            inside[size_t(y) * points + x] = 1;
        }
    }
    auto mask = std::make_shared<std::vector<uint32_t>>(size_t(side) * side / 32);
    for (int y = 0; y < side; ++y)
      for (int x = 0; x < side; ++x) {
        const uint8_t *at = &inside[size_t(y * 2) * points + x * 2];
        if (at[0] && at[2] && at[points + 1] && at[points * 2] && at[points * 2 + 2])
          (*mask)[size_t(y * side + x) / 32] |= 1u << ((y * side + x) & 31);
      }
    body.mask = std::move(mask);
  }

  std::shared_ptr<Mesh> WaterBodies::mesh(uint32_t up, float metersPerUnit) {
    if (m_mesh && m_meshUp == up && m_meshUnits == metersPerUnit)
      return m_mesh;
    m_meshUp = up;
    m_meshUnits = metersPerUnit;
    auto surface = std::make_shared<Surface>();
    uint32_t flat[2];
    axes(up, flat);
    constexpr int half = int(waterRingCells) / 2, side = int(waterRingCells) + 1;
    float spacing = waterRingSpacing / metersPerUnit;
    for (uint32_t ring = 0; ring < waterRings; ++ring, spacing *= 4) {
      const auto base = uint32_t(surface->vertices.size());
      const bool last = ring + 1 == waterRings;
      for (int y = -half; y <= half; ++y)
        for (int x = -half; x <= half; ++x) {
          Vertex v{};
          v.position[flat[0]] = x * spacing;
          v.position[flat[1]] = y * spacing;
          std::fill_n(v.color, 4, 1.f);
          // What vertex-skin.comp places it by, in place of the normal and
          // the texture coordinates it writes: the ring, and on the ring's
          // rim the ways to the two vertices of the coarser ring it lies
          // between (so that no gap opens there).
          float ways[2][2] = {};
          const bool rimX = std::abs(x) == half, rimY = std::abs(y) == half;
          if (!last && (rimX || rimY)) {
            const int along = rimX ? 1 : 0, at = rimX ? y : x;
            const int before = int(std::floor(at / 4.f)) * 4, after = at % 4 ? before + 4 : before;
            ways[0][along] = (before - at) * spacing;
            ways[1][along] = (after - at) * spacing;
          }
          v.normal[0] = ways[0][0], v.normal[1] = ways[0][1];
          v.normal[2] = float(ring) + (!last && (rimX || rimY) ? .5f : 0.f);
          v.uv[0] = ways[1][0], v.uv[1] = ways[1][1];
          surface->vertices.push_back(v);
        }
      for (int y = -half; y < half; ++y)
        for (int x = -half; x < half; ++x) {
          if (ring && x >= -half / 4 && x < half / 4 && y >= -half / 4 && y < half / 4)
            continue; // the finer ring's
          const uint32_t i = base + uint32_t((y + half) * side + x + half);
          for (uint32_t k : {0u, 1u, uint32_t(side) + 1, 0u, uint32_t(side) + 1, uint32_t(side)})
            surface->indices.push_back(i + k);
        }
    }
    surface->bonesPerVertex = 1;
    surface->weights.assign(surface->vertices.size(), 1.f);
    surface->bones.assign(surface->vertices.size(), 0u);
    m_mesh = std::make_shared<Mesh>();
    m_mesh->surfaces.push_back(std::move(surface));
    return m_mesh;
  }

  std::shared_ptr<Mesh> dropMesh(uint32_t count) {
    auto surface = std::make_shared<Surface>();
    surface->vertices.reserve(count * 6);
    surface->indices.reserve(count * 24);
    for (uint32_t drop = 0; drop < count; ++drop) {
      const uint32_t base = drop * 6;
      for (int c = 0; c < 6; ++c) {
        Vertex v{};
        v.position[c / 2] = v.normal[c / 2] = c % 2 ? -1.f : 1.f;
        std::fill_n(v.color, 4, 1.f);
        surface->vertices.push_back(v);
      }
      for (uint32_t face = 0; face < 8; ++face) {
        const uint32_t x = base + (face & 1), y = base + 2 + (face >> 1 & 1), z = base + 4 + (face >> 2);
        const bool turned = ((face & 1) + (face >> 1 & 1) + (face >> 2)) % 2;
        for (uint32_t i : {x, turned ? z : y, turned ? y : z})
          surface->indices.push_back(i);
      }
    }
    surface->bonesPerVertex = 1;
    surface->weights.assign(surface->vertices.size(), 1.f);
    surface->bones.assign(surface->vertices.size(), 0u);
    auto mesh = std::make_shared<Mesh>();
    mesh->surfaces.push_back(std::move(surface));
    return mesh;
  }

  void WaterBodies::addSpray(NativeResources &resources, const Draw &water) {
    if (!m_drops) {
      m_drops = dropMesh(waterDrops);
      m_dropMaterial = std::make_shared<Material>();
      m_dropMaterial->pbr = true;
      m_dropMaterial->roughness = .12f;
      auto pale = std::make_shared<Texture>();
      pale->pixels = {1, 1, true, {{205, 212, 216, 255}}};
      pale->hash = pale->fingerprint();
      m_dropMaterial->texture = std::move(pale);
    }
    Draw draw;
    draw.mesh = m_drops;
    draw.surface = m_drops->surfaces.front();
    draw.material = m_dropMaterial;
    draw.instanceId = water.instanceId + 0x100;
    draw.indexCount = uint32_t(draw.surface->indices.size());
    draw.classification = 1;
    draw.rasterVisible = false;
    draw.doubleSided = true;
    draw.cameraOnly = true;
    draw.bones = water.bones; // (it moves every frame)
    draw.water = water.water;
    draw.waterSpray = true;
    resources.addDraw(std::move(draw));
  }

  namespace {
    // Whether a box may be in the view, or a little beside it: a mesh that comes
    // back needs a frame.
    bool inView(const float *clip, const float (&low)[3], const float (&high)[3]) {
      constexpr float beside = 1.3f;
      for (int plane = 0; plane < 5; ++plane) { // left, right, below, above, behind
        float farthest = 0;
        for (int k = 0; k < 4; ++k) {
          const float n = plane == 4 ? clip[k * 4 + 3]
                                     : clip[k * 4 + 3] * beside + (plane & 1 ? -1.f : 1.f) * clip[k * 4 + plane / 2];
          farthest += k == 3 ? n : std::max(n * low[k], n * high[k]);
        }
        if (farthest < 0)
          return false;
      }
      return true;
    }
  } // namespace

  WaterFrame WaterBodies::update(NativeResources &resources, const float eye[3], uint32_t up, float metersPerUnit,
                                 bool spray, const float *clip) {
    if (m_updates++ % findEvery == 0)
      find(resources, up);
    uint32_t flat[2];
    axes(up, flat);
    // The nearest bodies, those already simulated first among equals.
    std::vector<std::pair<float, const Group *>> nearby;
    for (const auto &group : m_groups) {
      float distance = 1e30f;
      for (const auto &box : group.boxes) {
        const float x = std::max({box[0] - eye[flat[0]], eye[flat[0]] - box[2], 0.f});
        const float y = std::max({box[1] - eye[flat[1]], eye[flat[1]] - box[3], 0.f});
        distance = std::min(distance, std::hypot(x, y, eye[up] - group.height));
      }
      distance *= metersPerUnit;
      const bool kept = std::find(m_hashes.begin(), m_hashes.end(), group.hash) != m_hashes.end();
      if (distance - (kept ? 5.f : 0.f) < reachMeters)
        nearby.push_back({distance - (kept ? 1.f : 0.f), &group});
    }
    std::sort(nearby.begin(), nearby.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    if (nearby.size() > waterSlots)
      nearby.resize(waterSlots);
    for (uint32_t i = 0; i < waterSlots; ++i)
      if (m_hashes[i] &&
          std::none_of(nearby.begin(), nearby.end(), [&](const auto &n) { return n.second->hash == m_hashes[i]; })) {
        m_hashes[i] = 0;
        m_bodies[i] = {};
      }
    WaterFrame frame;
    frame.up = up;
    frame.unitsPerMeter = 1 / metersPerUnit;
    // The mesh moves by its coarsest cell: every vertex then stays where some
    // vertex was.
    const float step = waterRingSpacing * 16 / metersPerUnit;
    for (const auto &[distance, group] : nearby) {
      auto slot = uint32_t(std::find(m_hashes.begin(), m_hashes.end(), group->hash) - m_hashes.begin());
      if (slot == waterSlots) {
        slot = uint32_t(std::find(m_hashes.begin(), m_hashes.end(), 0ull) - m_hashes.begin());
        if (slot == waterSlots)
          continue;
        m_hashes[slot] = group->hash;
        m_bodies[slot].generation = ++m_generation;
        m_bodies[slot].height = group->height;
        cover(*group, metersPerUnit, m_bodies[slot]);
      }
      auto &body = m_bodies[slot];
      body.distance = distance;
      for (int a = 0; a < 2; ++a)
        body.centre[a] = std::floor(eye[flat[a]] / step + .5f) * step;
      // The camera alone meets the mesh: out of its view the flat surface does.
      body.seen = !clip;
      const float reach = waterMeshReach / metersPerUnit, rise = 2 / metersPerUnit;
      for (size_t i = 0; i < group->boxes.size() && !body.seen; ++i) {
        const auto &box = group->boxes[i];
        float low[3], high[3];
        bool within = true;
        for (int a = 0; a < 2; ++a) {
          low[flat[a]] = std::max(box[a], body.centre[a] - reach);
          high[flat[a]] = std::min(box[2 + a], body.centre[a] + reach);
          within = within && low[flat[a]] < high[flat[a]];
        }
        low[up] = body.height - rise;
        high[up] = body.height + rise * 4; // (the spray flies higher)
        body.seen = within && inView(clip, low, high);
      }
      if (!body.seen)
        continue;
      Draw draw = group->draw;
      draw.mesh = mesh(up, metersPerUnit);
      draw.surface = draw.mesh->surfaces.front();
      draw.surfaceIndex = 0;
      draw.instanceIndex = 0;
      draw.firstIndex = 0;
      draw.instanceId = 0x5741544552000001ull + slot; // "WATER"
      draw.classification = 1;
      draw.rasterVisible = false;
      // Bounce, reflection and shadow rays meet the flat surface instead
      // (water_waves.glsl): one surface to test, and a much cheaper one.
      draw.cameraOnly = true;
      draw.doubleSided = true;
      draw.model = identity();
      draw.water = slot + 1;
      auto bones = std::make_shared<std::vector<Matrix>>(1, identity());
      auto &bone = bones->front();
      bone[12 + flat[0]] = body.centre[0];
      bone[12 + flat[1]] = body.centre[1];
      bone[12 + up] = body.height;
      // Unused by skinning, and different every frame: it moves every frame.
      bone[3] = float(m_updates & 0xffff);
      draw.bones = std::move(bones);
      if (spray)
        addSpray(resources, draw);
      resources.addDraw(std::move(draw));
    }
    frame.bodies = m_bodies;
    return frame;
  }
} // namespace remix::scene
