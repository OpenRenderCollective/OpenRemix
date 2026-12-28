#include "scene/blood.h"
#include "scene/images.h"
#include "scene/physics.h"
#include "scene/resources.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <random>
#include <unordered_map>

namespace remix::scene {
  namespace {
    constexpr float lift = .1f;     // world units off the surface: as the engine's decals
    constexpr float planeReach = 6; // how far a tile's surfaces may lie off its plane, world units
    constexpr double fadeSeconds = 3;
    constexpr float leastArea = 150; // mm^2 of blood that a new tile is worth

    float dot(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
    void cross(const float a[3], const float b[3], float out[3]) {
      const float r[3] = {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
      std::copy(r, r + 3, out);
    }
    bool normalize(float v[3]) {
      const float length = std::sqrt(dot(v, v));
      if (!(length > 1e-12f))
        return false;
      for (int k = 0; k < 3; ++k)
        v[k] /= length;
      return true;
    }
    // A plane's texture axes: down (as gravity pulls along it) is along, or on
    // the level a fixed way.
    void planeAxes(const float normal[3], uint32_t up, float across[3], float along[3]) {
      float down[3] = {};
      down[up] = -1;
      const float sink = dot(down, normal);
      for (int k = 0; k < 3; ++k)
        along[k] = down[k] - normal[k] * sink;
      if (dot(along, along) < .03f) {
        float fixed[3] = {};
        fixed[(up + 1) % 3] = 1;
        const float off = dot(fixed, normal);
        for (int k = 0; k < 3; ++k)
          along[k] = fixed[k] - normal[k] * off;
      }
      normalize(along);
      cross(along, normal, across);
    }

    struct Random {
      std::mt19937 bits;
      explicit Random(uint32_t seed) : bits(seed * 2654435769u + 12345u) {}
      float uniform(float low = 0, float high = 1) {
        return low + (high - low) * (float(bits() >> 8) + .5f) * (1.f / 16777216.f);
      }
      float normal(float mean, float deviation) {
        const float r = std::sqrt(-2 * std::log(uniform())), a = 6.2831853f * uniform();
        return mean + deviation * r * std::cos(a);
      }
      float exponential(float mean) { return -mean * std::log(uniform()); }
      float gamma(float shape, float scale) { // Marsaglia and Tsang, shape above 1
        const float d = shape - 1.f / 3, c = 1 / std::sqrt(9 * d);
        for (;;) {
          const float x = normal(0, 1), v = std::pow(1 + c * x, 3.f);
          if (v > 0 && std::log(uniform()) < .5f * x * x + d - d * v + d * std::log(v))
            return d * v * scale;
        }
      }
      float pareto(float a) { return std::pow(uniform(), -1 / a) - 1; }
      int integer(int low, int high) { return low + int(bits() % uint32_t(high - low)); }
    };

    // Surfaces' object-space bounds (Surface's own belong to other threads).
    struct BoundsCache {
      struct Entry {
        std::weak_ptr<const Surface> surface;
        std::array<float, 6> bounds;
      };
      std::mutex lock;
      std::unordered_map<const Surface *, Entry> entries;
      std::array<float, 6> get(const std::shared_ptr<Surface> &surface) {
        {
          std::lock_guard guard(lock);
          const auto found = entries.find(surface.get());
          if (found != entries.end() && found->second.surface.lock() == surface)
            return found->second.bounds;
        }
        std::array<float, 6> b = {1e30f, 1e30f, 1e30f, -1e30f, -1e30f, -1e30f};
        for (const auto &v : surface->vertices)
          for (int k = 0; k < 3; ++k)
            b[k] = std::min(b[k], v.position[k]), b[3 + k] = std::max(b[3 + k], v.position[k]);
        std::lock_guard guard(lock);
        if (entries.size() > 65536)
          entries.clear();
        entries[surface.get()] = {surface, b};
        return b;
      }
    };
    BoundsCache &boundsCache() {
      static BoundsCache cache;
      return cache;
    }

    std::shared_ptr<Texture> writtenTexture(bool srgb, uint64_t hash, uint32_t side) {
      auto texture = std::make_shared<Texture>();
      texture->pixels.width = texture->pixels.height = side;
      texture->pixels.srgb = srgb;
      texture->pixels.mips.resize(bloodLevels);
      texture->gpuWritten = texture->dynamic = true;
      texture->updates = std::make_shared<TextureUpdates>();
      texture->hash = texture->contentHash = hash;
      texture->cutoutAlpha = 1; // no
      return texture;
    }
    // What a tile looks like, as the material of its decal.
    std::shared_ptr<Material> bloodMaterial(uint64_t hash) {
      auto material = std::make_shared<Material>();
      material->texture = writtenTexture(true, hash, bloodPainted);
      material->normalTexture = material->roughnessTexture = writtenTexture(false, hash + 1, bloodSide);
      material->remap[0].channel = 3;
      material->normalEncoding = 2;
      material->pbr = true;
      material->filter = 1;
      material->wrapU = material->wrapV = 0;
      material->sourceHash = hash;
      return material;
    }
  } // namespace

  namespace {
    // The game's own stains darken what they lie on: on dark ground they are
    // nearly black. So is this blood's colour a share of its surface's.
    float bloodShade(const Material *material) {
      if (!material)
        return 1;
      if (material->translucent || material->transmission)
        return -1;
      const auto &texture = material->texture;
      if (!texture || texture->gpuWritten || texture->dynamic)
        return 1;
      static std::mutex lock;
      static std::unordered_map<const Texture *, std::pair<std::weak_ptr<const Texture>, float>> known;
      {
        std::lock_guard guard(lock);
        const auto found = known.find(texture.get());
        if (found != known.end() && found->second.first.lock() == texture)
          return found->second.second;
      }
      // (After its upload an uncompressed texture keeps only its preview.)
      std::unique_lock pixelsLock(uncompressedPixelsMutex());
      const Texture *held = texture.get();
      if (held->encodedSource && !held->pixels.compressed && held->pixels.mips.empty() && held->pixels.preview.empty())
        held = held->encodedSource.get();
      const auto &p = held->pixels;
      const std::vector<uint8_t> *texels = nullptr;
      if (p.compressed)
        texels = &p.compressed->preview;
      else if (p.released)
        texels = &p.preview;
      else
        for (const auto &mip : p.mips)
          if (!texels || (mip.size() >= 256 && !mip.empty()))
            texels = &mip;
      float shade = 1;
      if (texels && texels->size() >= 4) {
        static const auto linear = [] {
          std::array<float, 256> table;
          for (int i = 0; i < 256; ++i)
            table[i] = std::pow(i / 255.f, 2.2f);
          return table;
        }();
        double red = 0;
        for (size_t i = 0; i + 3 < texels->size(); i += 4)
          red += linear[(*texels)[i]];
        shade = std::clamp(float(red / double(texels->size() / 4)) * material->tint[0] * 2.6f, .22f, 1.3f);
      }
      pixelsLock.unlock();
      std::lock_guard guard(lock);
      if (known.size() > 16384)
        known.clear();
      known[texture.get()] = {texture, shade};
      return shade;
    }
  } // namespace

  std::shared_ptr<BloodCanvas> bloodCanvas(uint64_t serial) {
    auto canvas = std::make_shared<BloodCanvas>();
    canvas->material = bloodMaterial(0x424c434e00000000ull + serial * 2);
    canvas->colour = canvas->material->texture;
    canvas->surface = canvas->material->normalTexture;
    return canvas;
  }

  std::shared_ptr<const BloodScene> bloodScene(const NativeResources &resources) {
    auto scene = std::make_shared<BloodScene>();
    const auto add = [&](const std::shared_ptr<const Mesh> &mesh, const Matrix &model,
                         const std::shared_ptr<const Material> &override) {
      if (mesh) {
        std::vector<float> shades;
        for (const auto &surface : mesh->surfaces)
          shades.push_back(surface ? bloodShade((override ? override
                                                          : resources.findMaterial(uint64_t(
                                                                reinterpret_cast<uintptr_t>(surface->material))))
                                                    .get())
                                   : 1);
        scene->meshes.push_back({mesh, model, std::move(shades)});
      }
    };
    if (resources.staticDrawn())
      resources.forEachStatic([&](const RetainedInstance &entry) {
        const auto &what = entry.description;
        constexpr uint32_t apart = REMIXAPI_INSTANCE_CATEGORY_BIT_SKY | REMIXAPI_INSTANCE_CATEGORY_BIT_DECAL_STATIC |
                                   REMIXAPI_INSTANCE_CATEGORY_BIT_DECAL_DYNAMIC;
        if (what.hidden || what.halo || what.maskSource || what.blend.enabled || (what.categoryFlags & apart))
          return;
        const auto mesh = resources.findMesh(what.mesh);
        const auto override = what.materialOverride ? resources.findMaterial(what.materialOverride) : nullptr;
        if (entry.locals.empty())
          add(mesh, what.model, override);
        else
          for (const auto &local : entry.locals)
            add(mesh, multiply(what.model, local), override);
      });
    // Without a static set, what the host says stands still.
    for (const auto &d : resources.draws())
      if (d.traced() && d.classification == 0 && !d.viewModel && !d.blend.enabled && !d.bones && !d.decal && d.mesh &&
          d.surfaceIndex == 0)
        add(d.mesh, d.model, d.material);
    return scene;
  }

  std::vector<BloodDrop> bloodPattern(uint32_t seed, const float way[2], float steep, float size, float amount) {
    Random random(seed);
    std::vector<BloodDrop> drops;
    const float oblique = 1 / std::clamp(steep, .48f, 1.f), share = std::clamp(size, .2f, 1.6f) * amount;
    const float thicker = std::pow(size, .7f);
    const float side[2] = {-way[1], way[0]};
    const bool round = steep > .93f || random.uniform() < .15f;
    const auto turn = [&](float deviation, float (&out)[2]) {
      const float a = round ? random.uniform(0, 6.2831853f) : random.normal(0, deviation);
      for (int k = 0; k < 2; ++k)
        out[k] = way[k] * std::cos(a) + side[k] * std::sin(a);
    };
    const auto add = [&](float x, float y, float radius, const float (&to)[2], float stretch, float energy,
                         const float (&centre)[2]) {
      BloodDrop d;
      d.x = x * size, d.y = y * size;
      d.radius = std::max(radius * thicker, .5f);
      d.stretch = std::clamp(stretch, 1.f, 4.f);
      d.way[0] = to[0], d.way[1] = to[1];
      d.energy = energy;
      d.thick = std::clamp(.1f + radius * .035f, 0.f, .95f) * random.uniform(.55f, 1.15f);
      d.centre[0] = centre[0] * size, d.centre[1] = centre[1] * size;
      d.seed = random.bits();
      drops.push_back(d);
    };
    // One main splash and a few smaller ones beside it, each of gobs, strings
    // of drops and fine spatter.
    const int splashes = 1 + random.integer(1, 4);
    for (int s = 0; s < splashes; ++s) {
      float centre[2], weight = 1;
      if (!s)
        for (int k = 0; k < 2; ++k)
          centre[k] = way[k] * -45;
      else {
        weight = random.uniform(.25f, .6f);
        const float ahead = random.normal(30, 95), aside = random.normal(0, 80);
        for (int k = 0; k < 2; ++k)
          centre[k] = way[k] * ahead + side[k] * aside;
      }
      const float narrow = 24 * weight;
      for (int i = 0, n = int(random.integer(3, 7) * weight * std::min(amount, 2.f)) + 1; i < n; ++i) {
        float to[2];
        turn(.5f, to);
        const float ahead = random.normal(10, 38 * weight);
        add(centre[0] + random.normal(0, 30 * weight) + way[0] * ahead,
            centre[1] + random.normal(0, 30 * weight) + way[1] * ahead, random.uniform(9, 30) * std::sqrt(weight), to,
            std::pow(oblique, .8f), random.uniform(.6f, 1.3f), centre);
      }
      for (int i = 0, n = int(random.integer(12, 24) * weight * share) + 2; i < n; ++i) {
        float to[2];
        turn(.75f, to);
        const float x = centre[0] + random.normal(0, narrow), y = centre[1] + random.normal(0, narrow);
        const float length = random.gamma(2.4f, 50) * std::pow(oblique, .6f) * std::pow(weight, .4f);
        const float big = random.gamma(2.2f, 2.3f) * std::pow(weight, .3f), bend = random.normal(0, 18);
        for (int q = 0, m = random.integer(8, 34); q < m; ++q) {
          const float f = (q + random.uniform()) / m, off = random.normal(0, 1.5f + 11 * f) + bend * f * f;
          add(x + to[0] * (12 + length * f) - to[1] * off, y + to[1] * (12 + length * f) + to[0] * off,
              big * (1 - .75f * f) * random.uniform(.45f, 1.3f) + random.exponential(.8f) + .5f, to,
              1 + (oblique - 1) * (.3f + .6f * f) + f * .45f, random.uniform(.1f, .9f) * (1 - .5f * f), centre);
        }
      }
      for (int i = 0, n = int(620 * weight * share); i < n; ++i) {
        float to[2];
        turn(1.15f, to);
        const float reach = random.exponential(75) + random.exponential(35), away = reach * std::pow(oblique, .4f);
        add(centre[0] + random.normal(0, 28 * weight) + to[0] * away,
            centre[1] + random.normal(0, 28 * weight) + to[1] * away, std::min(random.pareto(1.9f) * .9f + .55f, 8.f),
            to, 1 + (oblique - 1) * .7f + std::min(reach / 420, .5f), random.uniform(0, .8f), centre);
      }
    }
    return drops;
  }

  float BloodTriangles::cast(const float from[3], const float way[3], float reach, size_t &triangle) const {
    float best = -1;
    const float *p = positions.data();
    for (size_t t = 0; t < count(); ++t, p += 9) {
      float e1[3], e2[3], s[3], h[3], q[3];
      for (int k = 0; k < 3; ++k)
        e1[k] = p[3 + k] - p[k], e2[k] = p[6 + k] - p[k], s[k] = from[k] - p[k];
      cross(way, e2, h);
      const float det = dot(e1, h);
      if (std::abs(det) < 1e-12f)
        continue;
      const float inverse = 1 / det, u = dot(s, h) * inverse;
      if (u < -1e-5f || u > 1 + 1e-5f)
        continue;
      cross(s, e1, q);
      const float v = dot(way, q) * inverse;
      if (v < -1e-5f || u + v > 1 + 1e-5f)
        continue;
      const float at = dot(e2, q) * inverse;
      if (at >= 0 && at <= reach && (best < 0 || at < best))
        best = at, triangle = t;
    }
    return best;
  }

  struct BloodPatches::Site {
    Splatter splatter;
    float units = 1, amount = 1;
    uint32_t up = 2;
    bool fly = true;
  };

  BloodPatches::Flight BloodPatches::fly(Site site) {
    Flight out;
    out.splatter = site.splatter;
    out.triangles = std::make_shared<BloodTriangles>();
    auto &triangles = out.triangles->positions;
    const auto &s = site.splatter;
    // The still surfaces around the hit: as far as its drops fly, and a tile more.
    const float reach = s.radius * 3 + 1.6f / site.units;
    float low[3], high[3];
    for (int k = 0; k < 3; ++k)
      low[k] = s.position[k] - reach, high[k] = s.position[k] + reach;
    constexpr size_t most = 60000 * 9;
    static const BloodScene nothing;
    for (const auto &[mesh, model, shades] : (s.scene ? *s.scene : nothing).meshes)
      for (size_t part = 0; part < mesh->surfaces.size(); ++part) {
        const auto &surface = mesh->surfaces[part];
        if (shades[part] < 0)
          continue;
        if (!surface || surface->vertices.empty() || surface->indices.empty() || surface->bonesPerVertex ||
            triangles.size() >= most)
          continue;
        const auto place = [&](const float p[3], float o[3]) {
          for (int k = 0; k < 3; ++k)
            o[k] = model[k] * p[0] + model[4 + k] * p[1] + model[8 + k] * p[2] + model[12 + k];
        };
        const auto bounds = boundsCache().get(surface);
        float least[3] = {1e30f, 1e30f, 1e30f}, greatest[3] = {-1e30f, -1e30f, -1e30f};
        for (int c = 0; c < 8; ++c) {
          const float corner[3] = {bounds[c & 1 ? 3 : 0], bounds[c & 2 ? 4 : 1], bounds[c & 4 ? 5 : 2]};
          float o[3];
          place(corner, o);
          for (int k = 0; k < 3; ++k)
            least[k] = std::min(least[k], o[k]), greatest[k] = std::max(greatest[k], o[k]);
        }
        bool apart = false;
        for (int k = 0; k < 3; ++k)
          apart |= least[k] > high[k] || greatest[k] < low[k];
        if (apart)
          continue;
        const auto &v = surface->vertices;
        for (size_t i = 0; i + 2 < surface->indices.size() && triangles.size() < most; i += 3) {
          float p[9];
          bool fits = true;
          for (int c = 0; c < 3 && fits; ++c) {
            const uint32_t index = surface->indices[i + c];
            if ((fits = index < v.size()))
              place(v[index].position, p + 3 * c);
          }
          for (int k = 0; k < 3 && fits; ++k)
            fits = std::min({p[k], p[3 + k], p[6 + k]}) <= high[k] && std::max({p[k], p[3 + k], p[6 + k]}) >= low[k];
          if (fits)
            triangles.insert(triangles.end(), p, p + 9), out.triangles->shades.push_back(shades[part]);
        }
      }
    if (triangles.empty())
      return out;

    float normal[3] = {s.normal[0], s.normal[1], s.normal[2]}, across[3], along[3];
    if (!normalize(normal))
      return out;
    planeAxes(normal, site.up, across, along);
    // Where the blood comes from: in front of the surface it was found on.
    float from[3], incoming[3];
    for (int k = 0; k < 3; ++k)
      incoming[k] = s.position[k] - s.origin[k];
    Random random(s.seed ^ 0x5bd1e995u);
    float height = -dot(incoming, normal);
    if (dot(incoming, incoming) < 1 || height < 4) {
      // Not known: a pace off, somewhat aside.
      const float a = random.uniform(0, 6.2831853f), aside = random.uniform(0, 45);
      height = 45;
      for (int k = 0; k < 3; ++k)
        incoming[k] = -normal[k] * height + (across[k] * std::cos(a) + along[k] * std::sin(a)) * aside;
    }
    for (int k = 0; k < 3; ++k)
      from[k] = s.position[k] - incoming[k];
    const float steep = height / std::sqrt(dot(incoming, incoming));
    float way[2] = {dot(incoming, across), dot(incoming, along)};
    if (const float length = std::hypot(way[0], way[1]); length > 1e-3f)
      way[0] /= length, way[1] /= length;
    else
      way[0] = 1, way[1] = 0;

    const float millimetre = .001f / site.units; // world units
    const auto drops = bloodPattern(s.seed, way, steep, s.radius * site.units / .305f, s.amount * site.amount);
    float gravity[3] = {};
    gravity[site.up] = -9.81f / site.units;
    size_t wanted = 0;
    for (const auto &d : drops)
      wanted += d.radius > 2.2f;
    const size_t every = std::max<size_t>(wanted / 160, 1);
    size_t counted = 0;
    for (const auto &d : drops) {
      float to[3];
      for (int k = 0; k < 3; ++k)
        to[k] = s.position[k] + (across[k] * d.x + along[k] * d.y) * millimetre - from[k];
      size_t triangle = 0;
      const float at = out.triangles->cast(from, to, 2.2f, triangle);
      if (at < .02f)
        continue;
      Landed landed;
      landed.drop = d;
      const float *p = triangles.data() + triangle * 9;
      float e1[3], e2[3];
      for (int k = 0; k < 3; ++k) {
        landed.point[k] = from[k] + to[k] * at;
        e1[k] = p[3 + k] - p[k], e2[k] = p[6 + k] - p[k];
      }
      cross(e1, e2, landed.normal);
      if (!normalize(landed.normal))
        continue;
      const float facing = dot(landed.normal, to);
      if (facing > 0)
        for (float &n : landed.normal)
          n = -n;
      const float path = std::sqrt(dot(to, to));
      if (dot(landed.normal, normal) < .85f) {
        // Another surface than the splash's own: as it meets this one.
        float u[3], v[3];
        planeAxes(landed.normal, site.up, u, v);
        float x = dot(to, u), y = dot(to, v);
        const float length = std::hypot(x, y);
        landed.drop.way[0] = length > 1e-4f * path ? x / length : 1;
        landed.drop.way[1] = length > 1e-4f * path ? y / length : 0;
        landed.drop.stretch = std::clamp(path / std::max(std::abs(facing), 1e-3f * path), 1.f, 3.2f);
        landed.drop.energy *= .6f;
      }
      if (site.fly && !s.settled) {
        // Big drops are thrown slower than the fine ones.
        const float distance = path * at * site.units;
        // (All of them fast: a stain that comes later than a few frames after
        // the shot looks slow, however true a drop's flight is.)
        const float speed = random.uniform(35, 70) / (1 + d.radius * .03f), begin = random.uniform(0, .008f);
        const float seconds = std::clamp(distance / speed, .004f, .03f);
        landed.seconds = begin + seconds;
        if (d.radius > 2.2f && counted++ % every == 0) {
          BloodFlier flier;
          flier.birth = begin;
          flier.seconds = seconds;
          for (int k = 0; k < 3; ++k) {
            flier.start[k] = from[k];
            flier.velocity[k] = to[k] * at / seconds - .5f * gravity[k] * seconds;
            flier.colour[k] = s.thin[k] * .6f + s.deep[k] * .4f;
          }
          flier.radius = std::clamp(d.radius * .3f, .8f, 6.f) * millimetre;
          out.fliers.push_back(flier);
        }
      }
      out.landed.push_back(landed);
    }
    return out;
  }

  BloodPatches::~BloodPatches() = default; // (a running flight's future waits for it)

  void BloodPatches::clear() {
    m_planes.clear();
    m_tiles.clear();
    m_waiting.clear();
    m_landings.clear();
    m_flights.clear();
    m_fliers.clear();
    {
      std::lock_guard guard(m_reportLock);
      m_reports.clear();
    }
    m_shown.reset();
    m_airborne = 0;
    ++m_cleared;
  }

  BloodPatches::Plane &BloodPatches::planeFor(const Splatter &splatter, const float point[3], const float normal[3]) {
    // The plane it lies on, or one near enough that its surfaces still take
    // the blood: ground that is not flat then needs no plane for each triangle.
    Plane *best = nullptr;
    float least = 1e30f;
    for (auto &plane : m_planes) {
      if (!std::equal(plane.thin, plane.thin + 3, splatter.thin) ||
          !std::equal(plane.deep, plane.deep + 3, splatter.deep))
        continue;
      const float facing = dot(plane.normal, normal), off = std::abs(dot(plane.normal, point) - plane.distance);
      if (facing < .85f || off > planeReach * .8f || (facing > .999f && off > .3f))
        continue;
      const float score = off + (1 - facing) * 20;
      if (score < least)
        least = score, best = &plane;
    }
    if (best)
      return *best;
    Plane plane;
    plane.id = plane.group = ++m_planeSerial;
    std::copy(normal, normal + 3, plane.normal);
    planeAxes(normal, m_up, plane.across, plane.along);
    plane.distance = dot(normal, point);
    std::copy(splatter.thin, splatter.thin + 3, plane.thin);
    std::copy(splatter.deep, splatter.deep + 3, plane.deep);
    return m_planes.emplace_back(plane);
  }

  BloodPatches::Entry *BloodPatches::tileAt(const Plane &plane, int32_t x, int32_t y,
                                            const std::shared_ptr<BloodTriangles> &triangles, const Splatter &splatter,
                                            double now) {
    for (auto &entry : m_tiles)
      if (entry.plane == plane.id && entry.place[0] == x && entry.place[1] == y)
        return &entry;
    if (!triangles)
      return nullptr;
    const double millimetres = m_units * 1000.0, side = double(bloodInner) * m_millimetres;
    auto surface = std::make_shared<Surface>();
    double shade = 0, shaded = 0;
    using Point = std::array<double, 5>; // the place, and in the tile, 0 to 1
    const float *p = triangles->positions.data();
    for (size_t t = 0; t < triangles->count(); ++t, p += 9) {
      float e1[3], e2[3], n[3];
      for (int k = 0; k < 3; ++k)
        e1[k] = p[3 + k] - p[k], e2[k] = p[6 + k] - p[k];
      cross(e1, e2, n);
      if (!normalize(n) || std::abs(dot(n, plane.normal)) < .6f)
        continue;
      if (dot(n, plane.normal) < 0)
        for (float &c : n)
          c = -c;
      std::vector<Point> polygon;
      for (int c = 0; c < 3; ++c) {
        const float *v = p + 3 * c;
        polygon.push_back({v[0], v[1], v[2], dot(v, plane.across) * millimetres / side - x,
                           dot(v, plane.along) * millimetres / side - y});
      }
      // Clipped to the tile's square, and to what is near its plane.
      for (int edge = 0; edge < 6 && polygon.size() >= 3; ++edge) {
        const auto inside = [&](const Point &q) {
          if (edge < 4) {
            const double value = q[3 + (edge >> 1)];
            return edge & 1 ? 1 - value : value;
          }
          const double off = q[0] * plane.normal[0] + q[1] * plane.normal[1] + q[2] * plane.normal[2] - plane.distance;
          return edge == 4 ? planeReach + off : planeReach - off;
        };
        std::vector<Point> kept;
        for (size_t i = 0; i < polygon.size(); ++i) {
          const Point &a = polygon[i], &b = polygon[(i + 1) % polygon.size()];
          const double da = inside(a), db = inside(b);
          if (da >= 0)
            kept.push_back(a);
          if ((da < 0) != (db < 0)) {
            const double f = da / (da - db);
            Point q;
            for (int k = 0; k < 5; ++k)
              q[k] = a[k] + (b[k] - a[k]) * f;
            kept.push_back(q);
          }
        }
        polygon = std::move(kept);
      }
      if (polygon.size() < 3)
        continue;
      double covers = 0;
      for (size_t i = 0; i < polygon.size(); ++i) {
        const Point &a = polygon[i], &b = polygon[(i + 1) % polygon.size()];
        covers += (a[3] * b[4] - a[4] * b[3]) * .5;
      }
      shade += std::abs(covers) * triangles->shades[t], shaded += std::abs(covers);
      const auto base = uint32_t(surface->vertices.size());
      for (const auto &q : polygon) {
        Vertex v{};
        for (int k = 0; k < 3; ++k) {
          v.position[k] = float(q[k] + n[k] * lift);
          v.normal[k] = n[k];
        }
        v.uv[0] = float((q[3] * bloodInner + bloodRim) / bloodSide);
        v.uv[1] = float((q[4] * bloodInner + bloodRim) / bloodSide);
        std::fill_n(v.color, 4, 1.f);
        surface->vertices.push_back(v);
      }
      for (uint32_t i = 2; i < polygon.size(); ++i)
        for (uint32_t k : {0u, i - 1, i})
          surface->indices.push_back(base + k);
    }
    if (surface->indices.empty())
      return nullptr;
    Entry entry;
    entry.plane = plane.id;
    entry.splatter = splatter.serial;
    entry.triangles = triangles;
    entry.hit = splatter;
    entry.hit.scene.reset();
    entry.place[0] = x, entry.place[1] = y;
    auto &tile = entry.tile;
    tile.serial = ++m_serial;
    auto material = bloodMaterial(0x424c4f4f44000000ull + tile.serial * 2);
    tile.colour = material->texture;
    tile.surface = material->normalTexture;
    tile.millimetres = m_millimetres;
    tile.seed = uint32_t(plane.id) * 977;
    tile.grain[0] = float(x) * bloodInner - bloodRim, tile.grain[1] = float(y) * bloodInner - bloodRim;
    float down[3] = {};
    down[m_up] = -1;
    tile.down[0] = dot(down, plane.across);
    tile.down[1] = dot(down, plane.along);
    const float share = shaded > 1e-9 ? float(shade / shaded) : 1;
    for (int k = 0; k < 3; ++k)
      tile.thin[k] = plane.thin[k] * share, tile.deep[k] = plane.deep[k] * share;
    tile.struck = tile.begun = now;
    tile.settled = splatter.settled;
    findFoot(entry, plane);
    auto &draw = entry.draw;
    draw.mesh = std::make_shared<Mesh>();
    draw.mesh->surfaces.push_back(surface);
    draw.surface = surface;
    draw.indexCount = uint32_t(surface->indices.size());
    draw.material = std::move(material);
    draw.instanceId = tile.colour->hash;
    draw.decal = true;
    draw.doubleSided = true;
    draw.depthWrite = false;
    draw.blend.enabled = true;
    m_tiles.push_back(std::move(entry));
    return &m_tiles.back();
  }

  BloodPatches::Entry *BloodPatches::find(uint64_t serial) {
    const auto found =
        std::find_if(m_tiles.begin(), m_tiles.end(), [&](const Entry &e) { return e.tile.serial == serial; });
    return found == m_tiles.end() ? nullptr : &*found;
  }

  // Where a wall's tile meets the floor: looked for straight down its face.
  void BloodPatches::findFoot(Entry &entry, const Plane &plane) {
    auto &tile = entry.tile;
    if (tile.down[1] < .9f || !entry.triangles)
      return;
    const float cell = m_millimetres * .001f / m_units; // world units
    const float tall = (bloodInner + 4) * cell;
    constexpr int columns = 9;
    float rows[columns];
    int first = -1, last = -1;
    for (int i = 0; i < columns; ++i) {
      rows[i] = -1;
      const float x = (float(entry.place[0]) + (i + .5f) / columns) * bloodInner * cell,
                  y = (float(entry.place[1]) * bloodInner - 2) * cell;
      float from[3], way[3];
      for (int k = 0; k < 3; ++k) {
        from[k] = plane.normal[k] * (plane.distance + .4f) + plane.across[k] * x + plane.along[k] * y;
        way[k] = plane.along[k] * tall;
      }
      size_t triangle = 0;
      const float at = entry.triangles->cast(from, way, 1, triangle);
      if (at < 0)
        continue;
      const float *p = entry.triangles->positions.data() + triangle * 9;
      float e1[3], e2[3], n[3];
      for (int k = 0; k < 3; ++k)
        e1[k] = p[3 + k] - p[k], e2[k] = p[6 + k] - p[k];
      cross(e1, e2, n);
      if (!normalize(n) || std::abs(n[m_up]) < .6f)
        continue;
      if (first < 0)
        for (int k = 0; k < 3; ++k)
          entry.footNormal[k] = n[m_up] < 0 ? -n[k] : n[k];
      rows[i] = std::clamp(at * (bloodInner + 4) - 2, 1.f, float(bloodInner - 1)) + bloodRim;
      first = first < 0 ? i : first, last = i;
    }
    if (first < 0)
      return;
    // (A line from the first column to the last: blood.comp takes it at the tile's edges.)
    const float slope = last > first ? (rows[last] - rows[first]) / float(last - first) : 0;
    tile.foot[0] = rows[first] - slope * (first + .5f);
    tile.foot[1] = rows[last] + slope * (columns - last - .5f);
    tile.foot[2] = first ? bloodRim + float(first) * bloodInner / columns : 0;
    tile.foot[3] = last < columns - 1 ? bloodRim + float(last + 1) * bloodInner / columns : float(bloodSide);
  }

  void BloodPatches::report(const std::vector<BloodReport> &reports) {
    std::lock_guard guard(m_reportLock);
    m_reports.insert(m_reports.end(), reports.begin(), reports.end());
  }

  // Where a tile's blood goes on: the tiles beside it, or the floor's at a wall's foot.
  void BloodPatches::follow(const BloodReport &report, double now) {
    Entry *entry = find(report.tile);
    if (!entry)
      return;
    if (report.moved)
      entry->tile.stirred = now;
    if (!entry->triangles || entry->going >= 0 || m_full)
      return;
    const auto plane =
        std::find_if(m_planes.begin(), m_planes.end(), [&](const Plane &p) { return p.id == entry->plane; });
    if (plane == m_planes.end())
      return;
    // (tileAt moves the tiles, planeFor the planes.)
    const Plane own = *plane;
    const auto triangles = entry->triangles;
    const Splatter hit = entry->hit;
    const int32_t x = entry->place[0], y = entry->place[1];
    for (uint32_t side = 0; side < 4; ++side) {
      if (!(report.wants & ~entry->tried & 1u << side))
        continue;
      entry->tried |= 1u << side;
      tileAt(own,
             x + (side == 0   ? -1
                  : side == 1 ? 1
                              : 0),
             y + (side == 2   ? -1
                  : side == 3 ? 1
                              : 0),
             triangles, hit, now);
      entry = find(report.tile);
    }
    if (!(report.wants & 16) || report.low > report.high || report.high >= bloodSide)
      return;
    const BloodTile wall = entry->tile;
    float up[3];
    std::copy_n(entry->footNormal, 3, up);
    const float cell = m_millimetres * .001f / m_units;
    for (uint32_t column = report.low;; column = std::min(column + 24, report.high)) {
      const float u = (float(x) * bloodInner + float(column) - bloodRim + .5f) * cell,
                  f = (float(column) - bloodRim) / float(bloodInner - 1),
                  v = (float(y) * bloodInner + wall.foot[0] + (wall.foot[1] - wall.foot[0]) * f - bloodRim) * cell;
      float point[3];
      for (int k = 0; k < 3; ++k)
        point[k] = own.normal[k] * (own.distance + cell) + own.across[k] * u + own.along[k] * v;
      const Plane floor = planeFor(hit, point, up);
      const float fu = dot(point, floor.across) / cell, fv = dot(point, floor.along) / cell;
      const auto fx = int32_t(std::floor(fu / bloodInner)), fy = int32_t(std::floor(fv / bloodInner));
      Entry *below = tileAt(floor, fx, fy, triangles, hit, now);
      if (below && std::none_of(below->tile.feeds.begin(), below->tile.feeds.end(),
                                [&](const BloodFeed &feed) { return feed.tile == wall.serial; })) {
        BloodFeed feed;
        feed.tile = wall.serial;
        const float cx = float(fx) * bloodInner - bloodRim + .5f, cy = float(fy) * bloodInner - bloodRim + .5f;
        const auto along = [&](const float axis[3], float (&out)[3]) {
          out[0] = dot(floor.across, axis), out[1] = dot(floor.along, axis);
          out[2] = dot(floor.normal, axis) * floor.distance / cell + cx * out[0] + cy * out[1];
        };
        along(own.across, feed.column);
        feed.column[2] -= float(x) * bloodInner - bloodRim + .5f;
        along(own.normal, feed.off);
        feed.off[2] -= own.distance / cell;
        below->tile.feeds.push_back(feed);
        if (below->tile.feeds.size() > 8)
          below->tile.feeds.erase(below->tile.feeds.begin());
        below->going = -1;
        // They run together from now on.
        uint64_t joined = 0;
        for (const auto &p : m_planes)
          if (p.id == floor.id)
            joined = p.group;
        uint64_t with = 0;
        for (const auto &p : m_planes)
          if (p.id == own.id)
            with = p.group;
        for (auto &p : m_planes)
          if (p.group == joined)
            p.group = with;
      }
      if (column >= report.high)
        break;
    }
  }

  // A hit on a canvas: all of its drops lie there at once.
  void BloodPatches::paint(const Splatter &splatter, const BloodSettings &settings, double now) {
    const auto &canvas = *splatter.canvas;
    auto entry =
        std::find_if(m_tiles.begin(), m_tiles.end(), [&](const Entry &e) { return e.canvas == splatter.canvas; });
    if (entry == m_tiles.end()) {
      Entry fresh;
      fresh.canvas = splatter.canvas;
      auto &tile = fresh.tile;
      tile.serial = ++m_serial;
      tile.colour = canvas.colour;
      tile.surface = canvas.surface;
      std::copy_n(canvas.thin.data(), 3, tile.thin);
      std::copy_n(canvas.deep.data(), 3, tile.deep);
      tile.begun = now;
      tile.settled = true;
      tile.canvas = true;
      tile.millimetres = std::clamp(2 * canvas.radius * m_units * 1000 / bloodSide, .2f, 20.f);
      tile.seed = splatter.seed;
      m_tiles.push_back(std::move(fresh));
      entry = std::prev(m_tiles.end());
    }
    auto &tile = entry->tile;
    entry->splatter = splatter.serial;
    tile.struck = now;
    tile.settled &= splatter.settled;
    // Round, or as it struck: no way is known.
    const float way[2] = {1, 0};
    const float wide = bloodSide * tile.millimetres, rim = bloodRim * tile.millimetres;
    for (const auto &d :
         bloodPattern(splatter.seed, way, 1, splatter.radius * m_units / .305f, splatter.amount * settings.amount)) {
      Waiting w;
      w.due = now;
      w.tile = tile.serial;
      auto &stamp = w.stamp;
      stamp.centre[0] = splatter.position[0] * wide - rim, stamp.centre[1] = splatter.position[1] * wide - rim;
      stamp.x = stamp.centre[0] + d.x, stamp.y = stamp.centre[1] + d.y;
      stamp.centre[0] += d.centre[0], stamp.centre[1] += d.centre[1];
      stamp.radius = d.radius, stamp.stretch = d.stretch;
      std::copy_n(d.way, 2, stamp.way);
      stamp.energy = d.energy, stamp.thick = d.thick;
      stamp.seed = d.seed;
      const float reach = d.radius * d.stretch;
      if (std::min(stamp.x, stamp.y) > -reach && std::max(stamp.x, stamp.y) < wide + reach)
        m_waiting.push_back(w);
    }
  }

  void BloodPatches::place(Flight &flight, const BloodSettings &, double now) {
    const auto &splatter = flight.splatter;
    const double millimetres = m_units * 1000.0, side = double(bloodInner) * m_millimetres;
    struct Part {
      std::vector<Waiting> stamps;
      float area = 0;
    };
    std::map<std::pair<uint64_t, std::pair<int32_t, int32_t>>, Part> parts;
    for (const auto &landed : flight.landed) {
      const auto &plane = planeFor(splatter, landed.point, landed.normal);
      const auto &d = landed.drop;
      const double x = dot(landed.point, plane.across) * millimetres, y = dot(landed.point, plane.along) * millimetres;
      const double reach = d.radius * d.stretch * (1.2 + d.energy) + 2 * m_millimetres;
      const auto tx = int32_t(std::floor(x / side)), ty = int32_t(std::floor(y / side));
      for (int32_t j = int32_t(std::floor((y - reach) / side)); j <= int32_t(std::floor((y + reach) / side)); ++j)
        for (int32_t i = int32_t(std::floor((x - reach) / side)); i <= int32_t(std::floor((x + reach) / side)); ++i) {
          auto &part = parts[{plane.id, {i, j}}];
          Waiting w;
          w.due = now + landed.seconds;
          auto &stamp = w.stamp;
          stamp.x = float(x - i * side), stamp.y = float(y - j * side);
          stamp.radius = d.radius, stamp.stretch = d.stretch;
          stamp.way[0] = d.way[0], stamp.way[1] = d.way[1];
          stamp.energy = d.energy, stamp.thick = d.thick;
          stamp.centre[0] = float(stamp.x + d.centre[0] - d.x), stamp.centre[1] = float(stamp.y + d.centre[1] - d.y);
          stamp.seed = d.seed;
          part.stamps.push_back(w);
          if (i == tx && j == ty)
            part.area += 3.1416f * d.radius * d.radius * d.stretch;
        }
    }
    for (auto &[key, part] : parts) {
      const auto plane =
          std::find_if(m_planes.begin(), m_planes.end(), [&](const Plane &p) { return p.id == key.first; });
      Entry *tile = tileAt(*plane, key.second.first, key.second.second,
                           part.area >= leastArea ? flight.triangles : nullptr, splatter, now);
      if (!tile)
        continue;
      tile->splatter = splatter.serial;
      tile->going = -1;
      tile->tile.fade = 1;
      tile->tile.settled &= splatter.settled;
      // (What it can run into is what this hit saw.)
      tile->triangles = flight.triangles;
      tile->tried = 0;
      for (auto &w : part.stamps) {
        w.tile = tile->tile.serial;
        m_waiting.push_back(w);
      }
    }
    if (!flight.fliers.empty()) {
      m_fliers.resize(bloodFliers);
      for (auto f : flight.fliers) {
        f.birth += float(now);
        m_airborne = std::max(m_airborne, double(f.birth) + f.seconds);
        m_fliers[m_nextFlier++ % bloodFliers] = f;
      }
      m_shown = std::make_shared<const std::vector<BloodFlier>>(m_fliers);
    }
  }

  BloodFrame BloodPatches::update(NativeResources &resources, const std::vector<Splatter> &splatters,
                                  const BloodSettings &settings, double now, uint32_t up, float metersPerUnit) {
    if (up != m_up || metersPerUnit != m_units || settings.millimetres != m_millimetres) {
      if (!m_tiles.empty() || !m_flights.empty())
        clear();
      m_up = up, m_units = metersPerUnit, m_millimetres = std::clamp(settings.millimetres, .5f, 8.f);
    }
    ++m_updates;
    for (const auto &s : splatters) {
      if (s.serial <= m_seen)
        continue;
      m_seen = s.serial;
      if (s.clear) {
        clear();
        continue;
      }
      if (s.canvas) {
        if (!s.canvas->gone)
          paint(s, settings, now);
        continue;
      }
      Site site;
      site.splatter = s;
      site.units = metersPerUnit;
      site.up = up;
      site.amount = settings.amount;
      site.fly = settings.fly;
      m_flights.push_back(
          std::async(std::launch::async, [site = std::move(site)]() mutable { return fly(std::move(site)); }));
    }
    const size_t limit = std::clamp(settings.tiles, 16u, maxBloodTiles);
    // A new hit shows in the same frame if its flight is found quickly.
    const auto patience = std::chrono::steady_clock::now() + std::chrono::microseconds(1500);
    for (auto it = m_flights.begin(); it != m_flights.end();) {
      if (it->wait_until(patience) != std::future_status::ready) {
        ++it;
        continue;
      }
      auto flight = it->get();
      it = m_flights.erase(it);
      // What a map is stained with from the start (hundreds of decals, met at
      // once from the air) pushes nothing out and leaves room for a fight: past
      // three quarters it stays the host's own.
      if (flight.splatter.settled && size_t(std::count_if(m_tiles.begin(), m_tiles.end(), [](const Entry &e) {
                                       return !e.canvas;
                                     })) >= limit - limit / 4) {
        physics().splatterPlaced(flight.splatter.serial, false);
        continue;
      }
      place(flight, settings, now);
      const bool placed = std::any_of(m_tiles.begin(), m_tiles.end(),
                                      [&](const Entry &e) { return e.splatter == flight.splatter.serial; });
      physics().splatterPlaced(flight.splatter.serial, placed);
    }

    {
      std::vector<BloodReport> reports;
      {
        std::lock_guard guard(m_reportLock);
        reports.swap(m_reports);
      }
      for (const auto &r : reports)
        follow(r, now);
    }
    std::erase_if(m_tiles, [](const Entry &e) { return e.canvas && e.canvas->gone; });
    for (auto &e : m_tiles)
      if (e.canvas) {
        auto &tile = e.tile;
        for (int k = 0; k < 2; ++k)
          tile.down[k] = e.canvas->down[k];
        // Its grain lies the way blood first ran down it.
        const float slope = std::hypot(tile.down[0], tile.down[1]);
        if (!e.tried && slope > .35f) {
          e.tried = 1;
          for (int k = 0; k < 2; ++k)
            tile.grain[2 + k] = tile.down[k] / slope;
        }
        tile.group = ~tile.serial;
      } else {
        const auto plane =
            std::find_if(m_planes.begin(), m_planes.end(), [&](const Plane &p) { return p.id == e.plane; });
        e.tile.group = plane == m_planes.end() ? e.plane : plane->group;
      }

    // The drops that land now.
    const uint64_t drawn = taken.load(std::memory_order_acquire);
    std::erase_if(m_landings, [&](const BloodFrame::Landing &l) { return l.number <= drawn; });
    std::erase_if(m_waiting, [&](const Waiting &w) {
      if (w.due > now || m_landings.size() >= 16384)
        return false;
      const auto tile =
          std::find_if(m_tiles.begin(), m_tiles.end(), [&](const Entry &e) { return e.tile.serial == w.tile; });
      if (tile != m_tiles.end()) {
        tile->tile.struck = now;
        m_landings.push_back({++m_landing, w.tile, w.stamp});
      }
      return true;
    });

    // Past the limit the oldest blood makes way.
    size_t staying =
        std::count_if(m_tiles.begin(), m_tiles.end(), [](const Entry &e) { return e.going < 0 && !e.canvas; });
    m_full = staying > limit - limit / 8; // (a run does not push out older blood)
    while (staying > limit) {
      Entry *oldest = nullptr;
      for (auto &e : m_tiles)
        if (e.going < 0 && !e.canvas && (!oldest || e.tile.struck < oldest->tile.struck))
          oldest = &e;
      // All of its stain: single tiles gone would leave square holes in it.
      const uint64_t stain = oldest->splatter;
      for (auto &e : m_tiles)
        if (e.going < 0 && !e.canvas && e.splatter == stain)
          e.going = now, --staying;
      physics().splatterGone(stain);
    }
    // (While it fades it still takes memory and texture slots: of that, a quarter
    // of the limit at most, the longest faded first.)
    for (size_t all = size_t(std::count_if(m_tiles.begin(), m_tiles.end(), [](const Entry &e) { return !e.canvas; }));
         all > limit + limit / 4; --all) {
      auto first = m_tiles.end();
      for (auto it = m_tiles.begin(); it != m_tiles.end(); ++it)
        if (!it->canvas && it->going >= 0 && (first == m_tiles.end() || it->going < first->going))
          first = it;
      if (first == m_tiles.end())
        break;
      m_tiles.erase(first);
    }
    std::erase_if(m_tiles, [&](Entry &e) {
      if (e.going < 0)
        return false;
      e.tile.fade = float(1 - (now - e.going) / fadeSeconds);
      return e.tile.fade <= 0;
    });
    if (m_updates % 256 == 0)
      std::erase_if(m_planes, [&](const Plane &p) {
        return std::none_of(m_tiles.begin(), m_tiles.end(), [&](const Entry &e) { return e.plane == p.id; });
      });

    BloodFrame frame;
    frame.now = now;
    frame.cleared = m_cleared;
    frame.landings = m_landings;
    frame.tiles.reserve(m_tiles.size());
    for (auto &e : m_tiles) {
      for (int b = 0; b < 4; ++b) {
        const int32_t x = e.place[0] + (b == 0 ? -1 : b == 1 ? 1 : 0), y = e.place[1] + (b == 2 ? -1 : b == 3 ? 1 : 0);
        const auto beside = std::find_if(m_tiles.begin(), m_tiles.end(), [&](const Entry &o) {
          return o.plane == e.plane && o.place[0] == x && o.place[1] == y;
        });
        e.tile.beside[b] = beside == m_tiles.end() ? 0 : beside->tile.serial;
        if (beside != m_tiles.end() && !e.canvas)
          e.tile.torn = (e.tile.torn & ~(1u << b)) | uint32_t(beside->going >= 0) << b;
      }
      if (e.canvas)
        std::fill_n(e.tile.beside, 4, 0);
      frame.tiles.push_back(e.tile);
      if (!e.canvas)
        resources.addDraw(e.draw);
    }
    frame.gravity[up] = -9.81f / metersPerUnit;
    if (now < m_airborne && m_shown) {
      if (!m_flierMesh) {
        m_flierMesh = dropMesh(bloodFliers);
        m_flierMaterial = std::make_shared<Material>();
        m_flierMaterial->pbr = true;
        m_flierMaterial->roughness = .2f;
        auto white = std::make_shared<Texture>();
        white->pixels = {1, 1, true, {{255, 255, 255, 255}}};
        white->hash = white->fingerprint();
        m_flierMaterial->texture = std::move(white);
      }
      frame.fliers = m_shown;
      Draw draw;
      draw.mesh = m_flierMesh;
      draw.surface = m_flierMesh->surfaces.front();
      draw.material = m_flierMaterial;
      draw.instanceId = 0x424c4f4f44ffffffull;
      draw.indexCount = uint32_t(draw.surface->indices.size());
      draw.rasterVisible = false;
      draw.doubleSided = true;
      draw.cameraOnly = true;
      draw.bloodDrops = true;
      auto bones = std::make_shared<std::vector<Matrix>>(1, identity());
      bones->front()[3] = float(m_updates & 0xffff); // it moves every frame
      draw.bones = std::move(bones);
      resources.addDraw(std::move(draw));
    }
    return frame;
  }
} // namespace remix::scene
