#include "scene/fixtures.h"
#include "scene/emission.h"
#include "scene/trace_frame.h"
#include "scene/light_bvh.h"
#include <chrono>
#include <cmath>
#include <limits>
using namespace remix::scene;
using namespace remix::test;
int main() {
  auto response = [](unsigned fps) {
    EmissionHistory h;
    SphereLight l{};
    l.id = 1;
    l.triangle = 1;
    l.radiance[0] = 1;
    h.begin(1, 0, 1);
    h.apply(l, 7);
    h.end();
    for (unsigned f = 1; f <= fps; ++f) {
      l.radiance[0] = 3;
      h.begin(1, double(f) / fps, 1);
      h.apply(l, 7);
      h.end();
    }
    return l.radiance[0];
  };
  for (unsigned fps : {30u, 60u, 144u})
    require(std::abs(response(fps) - (3 - 2 * std::exp(-2.))) < 1e-5, "Emission smoothing depends on frame rate");
  EmissionHistory periodic;
  SphereLight animated{};
  animated.id = 9;
  animated.triangle = 1;
  double average = 0;
  for (unsigned f = 0; f <= 600; ++f) {
    animated.radiance[0] = 1 + .5f * std::sin(float(f) * 2 * 3.14159265359f / 60);
    periodic.begin(1, double(f) / 60, 1);
    periodic.apply(animated, 1);
    periodic.end();
    if (f > 540)
      average += animated.radiance[0] / 60;
  }
  require(std::abs(average - 1) < 1e-4, "Emission smoothing changed periodic mean radiance");
  EmissionHistory history;
  SphereLight source{};
  source.id = 4;
  source.triangle = 1;
  source.radiance[0] = 2;
  history.begin(1, 0, 1);
  history.apply(source, 5);
  history.end();
  require(source.radiance[0] == 2, "New emission fades in");
  source.radiance[0] = 0;
  history.begin(1, .01, 1);
  history.apply(source, 5);
  history.end();
  require(source.radiance[0] == 0 && history.size() == 0, "Disabled emission lingers");
  source.radiance[0] = 2;
  history.begin(1, .02, 1);
  history.apply(source, 5);
  history.end();
  source.radiance[0] = 4;
  source.corners[0][0] = 1;
  history.begin(1, .03, 1);
  history.apply(source, 5);
  history.end();
  require(source.radiance[0] == 4, "Geometry change retained stale emission");
  source.radiance[0] = 6;
  history.begin(1, .04, 1);
  history.apply(source, 6);
  history.end();
  require(source.radiance[0] == 6, "Material/layout change retained stale emission");
  history.begin(1, .05, 1);
  history.end();
  require(history.size() == 0, "Absent source history was retained");
  source.radiance[0] = 1;
  history.begin(1, .06, 2);
  history.apply(source, 6);
  history.end();
  source.radiance[0] = 8;
  history.begin(1, .07, 2);
  history.apply(source, 6);
  history.end();
  require(source.radiance[0] == 1, "Diagnostic freeze did not hold cast radiance");
  source.radiance[0] = 8;
  history.begin(2, .08, 2);
  history.apply(source, 6);
  history.end();
  require(source.radiance[0] == 8, "World change retained old cast radiance");
  Draw draw;
  draw.material = std::make_shared<Material>();
  draw.surface = std::make_shared<Surface>();
  draw.surface->vertices = {{{0, 0, 0}, {0, 0}, {}}, {{1, 0, 0}, {.49f, 0}, {}}, {{0, 1, 0}, {0, 1}, {}}};
  draw.surface->indices = {0, 1, 2};
  draw.instanceId = 5;
  auto &m = *draw.material;
  std::fill_n(m.emission, 3, 2.f);
  m.emissionTexture = std::make_shared<Texture>();
  m.emissionTexture->pixels = {2, 1, true, {{128, 0, 0, 255, 0, 255, 0, 255}}};
  const auto layout = emissionHistoryKey(draw, 0);
  m.emissionTexture->pixels.mips[0][0] = 64;
  require(emissionHistoryKey(draw, 0) == layout, "Animated texels invalidate emission history");
  m.emissionTexture->pixels.mips[0][0] = 128;
  draw.surface->vertices[0].uv[0] = .1f;
  require(emissionHistoryKey(draw, 0) != layout, "UV layout retained stale emission history");
  draw.surface->vertices[0].uv[0] = 0;
  m.emission[0] = 3;
  require(emissionHistoryKey(draw, 0) != layout, "Emission coefficient retained stale history");
  m.emission[0] = 2;
  const float uv[] = {1, 1, 0, 0};
  auto color = triangleEmission(draw, 0, uv);
  require(std::abs(color[0] - .43904f) < .0001f && color[1] == 0, "UV region/linear emission average");
  require(triangleEmission(draw, 0, uv) == color && m.emissionCache.size() == 1, "Emission reduction cache");
  auto light = triangleEmitter(draw, 0, color);
  require(light.triangle == 1 && std::abs(light.position[0] - 1.f / 3) < 1e-6f, "Area emitter centroid");
  LightBvh bvh;
  bvh.update({light});
  const float expected = .5f * color[0] * .2126f / (4 * 3.14159265359f);
  require(std::abs(bvh.nodes()[0].minimumPower[3] - expected) < 1e-6f, "Area emitter flux");
  draw.model[0] = 2;
  draw.model[5] = 3;
  draw.model[12] = 10;
  auto moved = triangleEmitter(draw, 0, color);
  require(moved.id == light.id && moved.corners[1][0] == 12, "Transform changed emitter identity");
  bvh.update({moved});
  require(bvh.refits == 1 && std::abs(bvh.nodes()[0].minimumPower[3] - 6 * expected) < 1e-6f, "Scaled area/refit");
  m.emissionTexture.reset();
  require(triangleEmission(draw, 0, uv)[0] == 2, "Constant emission fallback");
  // A blended draw lights by what it shows, its emission times its coverage:
  // the albedo's alpha (in the estimate), the vertices' alpha (in the
  // reduction) and the instance factor (in the emitters, without sampling again).
  {
    Draw glow = draw;
    glow.model = {};
    glow.model[0] = glow.model[5] = glow.model[10] = glow.model[15] = 1;
    glow.instanceId = 6;
    glow.surface = std::make_shared<Surface>(*draw.surface);
    for (auto &vertex : glow.surface->vertices)
      std::fill_n(vertex.color, 4, 1.f);
    glow.material = std::make_shared<Material>();
    std::fill_n(glow.material->emission, 3, 2.f);
    glow.material->texture = std::make_shared<Texture>();
    glow.material->texture->pixels = {1, 1, false, {{255, 255, 255, 64}}};
    require(triangleEmission(glow, 0, uv)[0] == 2, "An opaque draw's emission was weighed by coverage");
    glow.blend.enabled = true;
    glow.blend.alphaOpTexture = 3; // modulate
    glow.blend.alpha1 = 1;         // texture
    glow.blend.alpha2 = 3;         // instance factor
    glow.blend.factor = 0x80ffffffu;
    const float texture = 64 / 255.f, factor = 128 / 255.f;
    require(std::abs(triangleEmission(glow, 0, uv)[0] - 2 * texture) < 1e-5f, "Texture alpha did not weigh emission");
    const auto coverage = emissionCoverage(glow);
    require(coverage.texture && !coverage.vertex && std::abs(coverage.scale - factor) < 1e-6f,
            "Blended coverage read the wrong inputs");
    SurfaceEmissionCache cache;
    const std::array<float, 4> transform{1, 1, 0, 0};
    const auto reduction = cache.reduce(glow, transform);
    auto lights = cache.emitters(glow, reduction);
    require(lights->size() == 1 && std::abs((*lights)[0].radiance[0] - 2 * texture * factor) < 1e-5f,
            "The instance factor did not scale the emitter");
    glow.blend.factor = 0x40ffffffu; // fading
    lights = cache.emitters(glow, reduction);
    require(cache.reduce(glow, transform) == reduction &&
                std::abs((*lights)[0].radiance[0] - 2 * texture * (64 / 255.f)) < 1e-5f,
            "A fading draw was estimated again, or kept its old light");
    glow.blend.alpha2 = 2; // vertex alpha instead of the factor
    for (auto &vertex : glow.surface->vertices)
      vertex.color[3] = .5f;
    const auto vertexReduction = cache.reduce(glow, transform);
    require(vertexReduction != reduction && std::abs((*vertexReduction)[0].radiance[0] - texture) < 1e-5f,
            "Vertex alpha did not weigh the reduction");
  }
  remix::NativeResources resources;
  remixapi_MaterialInfoOpaqueEXT opaque{};
  opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
  opaque.albedoConstant = {1, 1, 1};
  opaque.opacityConstant = 1;
  opaque.alphaTestType = 7;
  remixapi_MaterialInfo info{};
  info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
  info.pNext = &opaque;
  info.hash = 1;
  info.emissiveIntensity = 2;
  info.emissiveColorConstant = {1, 0, 0};
  remixapi_MaterialHandle handle{};
  resources.createMaterial(info, handle);
  auto mesh = quad(resources, 2, handle);
  info.emissiveIntensity = std::numeric_limits<float>::quiet_NaN();
  rejected([&] { resources.createMaterial(info, handle); });
  resources.drawInstance(instance(mesh));
  require(resources.draws()[0].material->emission[0] == 2, "Rejected material replaced accepted emission");
  info.emissiveIntensity = 2;
  remixapi_MaterialInfoEmissionEXT policy{};
  policy.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_EMISSION_EXT;
  opaque.pNext = &policy;
  policy.suppressLightGeneration = 2;
  rejected([&] { resources.createMaterial(info, handle); });
  auto original = resources.draws()[0].material;
  policy.suppressLightGeneration = 1;
  resources.createMaterial(info, handle);
  resources.drawInstance(instance(mesh));
  auto suppressed = resources.draws().back();
  require(suppressed.material != original && suppressed.material->suppressEmissionLight &&
              suppressed.material->emission[0] == 2 && !original->suppressEmissionLight,
          "Emission policy replacement changed visible radiance or queued material");
  SurfaceEmissionCache cache;
  require(prepareTraceFrame({suppressed}, 0, false, cache).flatEmitters().empty(),
          "Visible-only material generated area lights");
  policy.suppressLightGeneration = 0;
  resources.createMaterial(info, handle);
  resources.drawInstance(instance(mesh));
  require(prepareTraceFrame({resources.draws().back()}, 0, false, cache).flatEmitters().size() == 2,
          "Re-enabling emission did not restore area lights");
  opaque.pNext = nullptr;
  resources.createMaterial(info, handle);
  resources.drawInstance(instance(mesh));
  require(!resources.draws().back().material->suppressEmissionLight,
          "Absent emission policy did not preserve default light generation");
  // Exercise every encoded channel value (sRGB-encoded: gamma 2.2).
  // Uniform texels have an analytic average independent of UV quadrature.
  m.emissionTexture = std::make_shared<Texture>();
  for (bool srgb : {false, true})
    for (unsigned byte = 0; byte < 256; ++byte) {
      m.emissionCache.clear();
      m.emissionTexture->pixels = {1, 1, srgb, {{uint8_t(byte), uint8_t(byte), uint8_t(byte), 255}}};
      const float encoded = byte / 255.f;
      const float linear = !srgb ? encoded : std::pow(encoded, 2.2f);
      const auto reduced = triangleEmission(draw, 0, uv);
      for (unsigned c = 0; c < 3; ++c)
        require(std::abs(reduced[c] - linear * m.emission[c]) < 1e-5f,
                "Encoded emission channel conversion changed energy");
    }
  // A dense skinned emitter (made again every frame it moves) is thinned to
  // about a thousand triangles that carry its power; a rigid one keeps all.
  {
    Draw dense;
    dense.material = std::make_shared<Material>();
    std::fill_n(dense.material->emission, 3, 3.f);
    dense.surface = std::make_shared<Surface>();
    auto &s = *dense.surface;
    const uint32_t count = 4000;
    double power = 0;
    for (uint32_t i = 0; i < count; ++i) {
      const float x = float(i), size = 1 + float(i % 7); // areas size^2 / 2
      s.vertices.push_back({{x, 0, 0}, {0, 0}, {}});
      s.vertices.push_back({{x + size, 0, 0}, {1, 0}, {}});
      s.vertices.push_back({{x, size, 0}, {0, 1}, {}});
      s.indices.insert(s.indices.end(), {3 * i, 3 * i + 1, 3 * i + 2});
      power += .5 * size * size * 3;
    }
    const std::array<float, 4> transform{1, 1, 0, 0};
    SurfaceEmissionCache rigid;
    require(rigid.reduce(dense, transform)->size() == count, "A rigid emitter's triangles were thinned");
    s.bonesPerVertex = 1;
    SurfaceEmissionCache skinned;
    const auto thinned = skinned.reduce(dense, transform);
    double kept = 0;
    for (const auto &t : *thinned) {
      const float size = 1 + float(t.index % 7);
      kept += .5 * size * size * t.radiance[0];
    }
    require(thinned->size() > 900 && thinned->size() < 1150, "A dense skinned emitter was not thinned to its budget");
    require(std::abs(kept / power - 1) < .05, "Thinning a skinned emitter changed its power");
  }
  // A portal rim is a new mesh at each step of its animation: its lights
  // are the same 256, with the mesh's power, whatever its triangles.
  {
    const auto rim = [](uint32_t count, double &power) {
      Draw draw;
      draw.material = std::make_shared<Material>();
      std::fill_n(draw.material->emission, 3, 1.f);
      draw.material->portalRim = std::make_shared<PortalRim>();
      draw.instanceId = 77;
      draw.model = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
      draw.surface = std::make_shared<Surface>();
      auto &s = *draw.surface;
      SurfaceEmissionCache::Reduction reduction;
      power = 0;
      for (uint32_t i = 0; i < count; ++i) {
        const float x = float(i), size = 1 + float(i % 5);
        s.vertices.push_back({{x, 0, 0}, {0, 0}, {}});
        s.vertices.push_back({{x + size, 0, 0}, {1, 0}, {}});
        s.vertices.push_back({{x, size, 0}, {0, 1}, {}});
        s.indices.insert(s.indices.end(), {3 * i, 3 * i + 1, 3 * i + 2});
        reduction.push_back({i, {2, 2, 2}, 0});
        power += .5 * size * size * 2;
      }
      std::vector<SphereLight> lights;
      triangleEmitters(draw, reduction, lights);
      return lights;
    };
    const auto area = [](const SphereLight &light) {
      const float *p = light.corners[0];
      const double a[3] = {light.corners[1][0] - p[0], light.corners[1][1] - p[1], light.corners[1][2] - p[2]},
                   b[3] = {light.corners[2][0] - p[0], light.corners[2][1] - p[1], light.corners[2][2] - p[2]};
      const double x = a[1] * b[2] - a[2] * b[1], y = a[2] * b[0] - a[0] * b[2], z = a[0] * b[1] - a[1] * b[0];
      return .5 * std::sqrt(x * x + y * y + z * z);
    };
    double largePower = 0, smallPower = 0;
    const auto large = rim(1200, largePower), sparse = rim(100, smallPower);
    require(large.size() == 256 && sparse.size() == 256, "A portal rim's lights follow its mesh's triangle count");
    double largeKept = 0, smallKept = 0;
    uint32_t lit = 0;
    for (size_t i = 0; i < 256; ++i) {
      require(large[i].id == sparse[i].id && large[i].rank == i && sparse[i].rank == i &&
                  large[i].group == sparse[i].group && (!i || large[i].id != large[i - 1].id),
              "A portal rim's lights changed identity with its mesh");
      largeKept += area(large[i]) * large[i].radiance[0];
      smallKept += area(sparse[i]) * sparse[i].radiance[0];
      lit += sparse[i].radiance[0] > 0;
    }
    require(std::abs(largeKept / largePower - 1) < 1e-4 && std::abs(smallKept / smallPower - 1) < 1e-4 && lit == 100,
            "A portal rim's lights do not carry its mesh's power");
  }
  std::puts("Emission color, atlas region, transforms, flux, caching and validation passed");
  // A mesh made anew every frame, its glow averaged in the background: nothing
  // of it stays once it is destroyed, also when it was never drawn again.
  {
    SurfaceEmissionCache cache;
    cache.mergeDistance = 1;
    Draw flame;
    auto glow = std::make_shared<Material>();
    std::fill_n(glow->emission, 3, 1.f);
    flame.material = glow;
    const std::array<float, 4> uv{1, 1, 0, 0};
    for (int frame = 0; frame < 300; ++frame) {
      auto surface = std::make_shared<Surface>();
      surface->vertices = {{{0, 0, 0}}, {{1, 0, 0}}, {{0, 1, 0}}};
      for (int i = 0; i < 100; ++i)
        surface->indices.insert(surface->indices.end(), {0, 1, 2});
      flame.surface = surface;
      cache.reduce(flame, uv);
      flame.surface = nullptr;
      if (frame % 100 == 99)
        cache.wait(); // this one's is done
      surface = nullptr;
      cache.prune();
    }
    require(cache.finished() > 2, "Surfaces were not averaged in the background");
    require(cache.cachedSurfaces() <= 1, "Surfaces that are gone stayed in the cache");
  }
  // Flames: a mesh of a few hundred triangles made anew every frame gives its
  // light in the one frame it is there; many at once share the frame's work.
  {
    Draw flame;
    auto glow = std::make_shared<Material>();
    std::fill_n(glow->emission, 3, 2.f);
    glow->emissionTexture = std::make_shared<Texture>();
    glow->emissionTexture->pixels = {2, 1, false, {{255, 255, 255, 255, 0, 0, 0, 255}}};
    flame.material = glow;
    flame.model = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    const std::array<float, 4> uv{1, 1, 0, 0};
    const auto fire = [&](int frame, unsigned triangles) {
      auto surface = std::make_shared<Surface>();
      for (unsigned i = 0; i < triangles; ++i) {
        const float x = float(i % 20) * .05f, y = float(i / 20) * .05f, u = float((i * 7 + unsigned(frame)) % 97) / 97;
        const uint32_t base = uint32_t(surface->vertices.size());
        surface->vertices.push_back({{x, y, 0}, {u, .5f}, {1, 1, 1, 1}});
        surface->vertices.push_back({{x + .05f, y, 0}, {u + .01f, .5f}, {1, 1, 1, 1}});
        surface->vertices.push_back({{x, y + .05f, 0}, {u, .5f}, {1, 1, 1, 1}});
        surface->indices.insert(surface->indices.end(), {base, base + 1, base + 2});
      }
      return surface;
    };
    const auto light = [&](SurfaceEmissionCache &cache) {
      const auto lights = cache.emitters(flame, cache.reduce(flame, uv));
      double sum = 0;
      for (const auto &l : *lights) {
        const double a[2] = {l.corners[1][0] - l.corners[0][0], l.corners[1][1] - l.corners[0][1]},
                     b[2] = {l.corners[2][0] - l.corners[0][0], l.corners[2][1] - l.corners[0][1]};
        sum += .5 * std::abs(a[0] * b[1] - a[1] * b[0]) * l.radiance[0];
      }
      return sum;
    };
    SurfaceEmissionCache cache, exact;
    cache.mergeDistance = 1;
    double worst = 0, milliseconds = 0;
    for (int frame = 0; frame < 200; ++frame) {
      flame.surface = fire(frame, 400);
      const double whole = light(exact);
      glow->emissionCache.clear();
      const auto start = std::chrono::steady_clock::now();
      const double now = light(cache);
      milliseconds += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() / 200;
      worst = std::max(worst, std::abs(now / whole - 1));
      flame.surface = nullptr;
      cache.prune();
      exact.prune();
    }
    std::printf("Flames of 400 triangles made anew: light within %.0f %%, %.2f ms each\n", 100 * worst, milliseconds);
    require(worst < .25, "A mesh made anew every frame does not give its light");
    std::vector<std::shared_ptr<Surface>> many;
    unsigned lit = 0;
    for (int i = 0; i < 12; ++i) {
      many.push_back(flame.surface = fire(i, 400));
      lit += light(cache) > 0;
    }
    require(lit == 12, "Of a dozen new flames in a frame some gave no light");
    // What stays takes its whole estimate.
    cache.wait();
    flame.surface = many[0];
    require(std::abs(light(cache) / light(exact) - 1) < 1e-3, "A surface that stayed kept its first estimate");
  }
}
