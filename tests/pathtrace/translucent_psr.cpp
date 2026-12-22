// GPU verification and pass-timer benchmark for translucent PSR (glass spheres
// and Source-style water with fog): compares translucentPsr=0 vs translucentPsr=1
// under DLSS Ray Reconstruction (or NRD + TAA fallback) against an accumulated
// reference.
#include "api/exports.h"
#include "api/state.h"
#include "runtime/prepared.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <remix/remix_native_ext.h>
#include <remix/remix_reconstruction_ext.h>
#include <string>
#include <vector>

namespace {
  void ok(remixapi_ErrorCode code, const char *what) {
    if (code) {
      std::fprintf(stderr, "%s failed: %x\n", what, unsigned(code));
      std::exit(1);
    }
  }
  struct V3 {
    float x, y, z;
  };
  V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
  V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
  V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
  V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
  V3 normalize(V3 a) {
    const float l = std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z);
    return l > 1e-8f ? a * (1 / l) : V3{0, 0, 1};
  }
  uint32_t packColor(float r, float g, float b, float a = 1) {
    auto c = [](float v) { return uint32_t(std::clamp(v, 0.f, 1.f) * 255 + .5f); };
    return c(a) << 24 | c(r) << 16 | c(g) << 8 | c(b);
  }
  struct Batch {
    std::vector<remixapi_HardcodedVertex> vertices;
    std::vector<uint32_t> indices;
    void vertex(V3 p, V3 n, float u, float v, uint32_t c) {
      remixapi_HardcodedVertex out{};
      out.position[0] = p.x;
      out.position[1] = p.y;
      out.position[2] = p.z;
      out.normal[0] = n.x;
      out.normal[1] = n.y;
      out.normal[2] = n.z;
      out.texcoord[0] = u;
      out.texcoord[1] = v;
      out.color = c;
      vertices.push_back(out);
    }
    void quad(V3 centre, V3 right, V3 up, uint32_t c) {
      const auto base = uint32_t(vertices.size());
      const V3 n = normalize(cross(right, up));
      vertex(centre - right - up, n, 0, 1, c);
      vertex(centre + right - up, n, 1, 1, c);
      vertex(centre + right + up, n, 1, 0, c);
      vertex(centre - right + up, n, 0, 0, c);
      indices.insert(indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    }
    void sphere(V3 centre, float radius, uint32_t stacks, uint32_t slices) {
      constexpr float pi = 3.14159265358979323846f;
      const auto base = uint32_t(vertices.size());
      for (uint32_t i = 0; i <= stacks; ++i) {
        const float v = float(i) / float(stacks);
        const float phi = v * pi;
        const float sp = std::sin(phi), cp = std::cos(phi);
        for (uint32_t j = 0; j <= slices; ++j) {
          const float u = float(j) / float(slices);
          const float theta = u * 2 * pi;
          const V3 n{sp * std::cos(theta), cp, sp * std::sin(theta)};
          vertex(centre + n * radius, n, u, v, 0xffffffff);
        }
      }
      const uint32_t stride = slices + 1;
      for (uint32_t i = 0; i < stacks; ++i) {
        for (uint32_t j = 0; j < slices; ++j) {
          const uint32_t a = base + i * stride + j;
          const uint32_t b = a + stride;
          indices.insert(indices.end(), {a, b, a + 1, a + 1, b, b + 1});
        }
      }
    }
  };
  struct Stats {
    std::vector<double> samples;
    void add(double v) { samples.push_back(v); }
    double mean() const {
      double sum = 0;
      for (double v : samples)
        sum += v;
      return samples.empty() ? 0 : sum / double(samples.size());
    }
    double median() const {
      if (samples.empty())
        return 0;
      auto copy = samples;
      std::nth_element(copy.begin(), copy.begin() + copy.size() / 2, copy.end());
      return copy[copy.size() / 2];
    }
  };
} // namespace

int main(int argc, char **argv) {
  const auto outputDir =
      argc > 1 ? std::filesystem::absolute(argv[1]) : std::filesystem::current_path() / "translucent-psr-out";
  std::filesystem::create_directories(outputDir);
  const uint32_t width = 1280, height = 720;
  const uint32_t warmup = 48, frames = 90;

  remixapi_Interface api{};
  remixapi_InitializeLibraryInfo init{};
  init.sType = REMIXAPI_STRUCT_TYPE_INITIALIZE_LIBRARY_INFO;
  init.version = REMIXAPI_VERSION_MAKE(0, 1003, 0);
  ok(remixapi_InitializeLibrary(&init, &api), "InitializeLibrary");
  remixapi_StartupInfo startup{};
  startup.sType = REMIXAPI_STRUCT_TYPE_STARTUP_INFO;
#if !defined(_WIN32)
  startup.windowWidth = width;
  startup.windowHeight = height;
#endif
  ok(api.Startup(&startup), "Startup");

  remixapi_BackendCapabilitiesEXT caps{};
  caps.structSize = sizeof(caps);
  ok(remixapi_GetBackendCapabilitiesEXT(&caps), "GetBackendCapabilitiesEXT");
  if (!(caps.supportedBackends & 2)) {
    ok(api.Shutdown(), "Shutdown");
    return 77;
  }

  ok(api.SetConfigVariable("rtx.native.backend", "pathtrace"), "backend");
  ok(api.SetConfigVariable("rtx.native.vsync", "0"), "vsync");
  ok(api.SetConfigVariable("rtx.native.gpuPassTimers", "1"), "gpuPassTimers");
  auto config = [&](const char *key, const char *value) {
    ok(api.SetConfigVariable((std::string("rtx.native.pathtrace.") + key).c_str(), value), key);
  };
  config("autoExposure", "0");
  config("exposure", "1.0");
  config("bloom", "0");
  config("primaryVisibility", "raster");
  config("denoiser", "reblur-sh");
  config("taa", "1");
  config("dlssQuality", "native-aa");
  config("dlssRayReconstruction", "1");
  config("upscaler", "auto");
  config("samples", "1");
  config("bounces", "8");

  uint64_t nextId = 1000;
  auto createMesh = [&](const Batch &batch, remixapi_MaterialHandle mat) {
    remixapi_MeshInfoSurfaceTriangles surf{};
    surf.vertices_values = batch.vertices.data();
    surf.vertices_count = batch.vertices.size();
    surf.indices_values = batch.indices.data();
    surf.indices_count = batch.indices.size();
    surf.material = mat;
    remixapi_MeshInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
    info.hash = nextId++;
    info.surfaces_values = &surf;
    info.surfaces_count = 1;
    remixapi_MeshHandle handle{};
    ok(api.CreateMesh(&info, &handle), "CreateMesh");
    return handle;
  };
  auto createOpaqueMat = [&](float r, float g, float b, float rough = 0.8f) {
    remixapi_MaterialInfoOpaqueEXT op{};
    op.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    op.albedoConstant = {r, g, b};
    op.opacityConstant = 1;
    op.roughnessConstant = rough;
    op.alphaTestType = 7;
    remixapi_MaterialInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    info.pNext = &op;
    info.hash = nextId++;
    remixapi_MaterialHandle handle{};
    ok(api.CreateMaterial(&info, &handle), "CreateMaterial");
    return handle;
  };

  // Materials: room walls/floor, Refract thin glass sphere, thick solid glass sphere, Source water with fog.
  const auto matWhite = createOpaqueMat(0.75f, 0.75f, 0.72f, 0.85f);
  const auto matRed = createOpaqueMat(0.75f, 0.15f, 0.12f, 0.8f);
  const auto matGreen = createOpaqueMat(0.15f, 0.65f, 0.2f, 0.8f);
  const auto matSand = createOpaqueMat(0.7f, 0.6f, 0.42f, 0.9f);

  remixapi_MaterialInfoTranslucentEXT refractInfo{};
  refractInfo.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
  refractInfo.refractiveIndex = 1.5f;
  refractInfo.transmittanceColor = {0.96f, 0.98f, 0.98f};
  refractInfo.transmittanceMeasurementDistance = 0.0625f;
  refractInfo.thinWallThickness_hasvalue = 1;
  refractInfo.thinWallThickness_value = 0.0625f;
  remixapi_MaterialInfo refractMatInfo{};
  refractMatInfo.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
  refractMatInfo.pNext = &refractInfo;
  refractMatInfo.hash = nextId++;
  remixapi_MaterialHandle matRefractGlass{};
  ok(api.CreateMaterial(&refractMatInfo, &matRefractGlass), "matRefractGlass");

  remixapi_MaterialInfoTranslucentEXT thickGlassInfo{};
  thickGlassInfo.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
  thickGlassInfo.refractiveIndex = 1.5f;
  thickGlassInfo.transmittanceColor = {0.82f, 0.95f, 0.88f};
  thickGlassInfo.transmittanceMeasurementDistance = 2.0f;
  remixapi_MaterialInfo thickGlassMatInfo{};
  thickGlassMatInfo.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
  thickGlassMatInfo.pNext = &thickGlassInfo;
  thickGlassMatInfo.hash = nextId++;
  remixapi_MaterialHandle matThickGlass{};
  ok(api.CreateMaterial(&thickGlassMatInfo, &matThickGlass), "matThickGlass");

  remixapi_MaterialTranslucentFogEXT waterFog{};
  waterFog.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_TRANSLUCENT_FOG_EXT;
  waterFog.fogStart = 0.25f;
  waterFog.fogEnd = 6.0f;
  waterFog.refractTint = {1.f, 1.f, 1.f};
  remixapi_MaterialInfoTranslucentEXT waterInfo{};
  waterInfo.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
  waterInfo.pNext = &waterFog;
  waterInfo.refractiveIndex = 1.333f;
  waterInfo.transmittanceColor = {0.06f, 0.20f, 0.24f};
  waterInfo.transmittanceMeasurementDistance = 2.5f;
  remixapi_MaterialInfo waterMatInfo{};
  waterMatInfo.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
  waterMatInfo.pNext = &waterInfo;
  waterMatInfo.hash = nextId++;
  remixapi_MaterialHandle matWater{};
  ok(api.CreateMaterial(&waterMatInfo, &matWater), "matWater");

  // Glossy PBR alpha-blended glass (matches SourcePT phoenix_storms/glass from PHX glass props:
  // opacityConstant=1 + useDrawCallAlphaState=1 + draw-call alpha 52/255 -> untinted kind=2).
  remixapi_MaterialMetalColorEXT phxMetal{};
  phxMetal.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_METAL_COLOR_EXT;
  phxMetal.color = {1.f, 1.f, 1.f};
  remixapi_MaterialInfoOpaqueEXT phxGlassInfo{};
  phxGlassInfo.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
  phxGlassInfo.pNext = &phxMetal;
  phxGlassInfo.albedoConstant = {0.086f, 0.020f, 0.208f};
  phxGlassInfo.opacityConstant = 1.0f;
  phxGlassInfo.roughnessConstant = 0.20f;
  phxGlassInfo.metallicConstant = 1.0f;
  phxGlassInfo.alphaTestType = 7;
  phxGlassInfo.useDrawCallAlphaState = 1;
  remixapi_MaterialInfo phxGlassMatInfo{};
  phxGlassMatInfo.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
  phxGlassMatInfo.pNext = &phxGlassInfo;
  phxGlassMatInfo.hash = nextId++;
  remixapi_MaterialHandle matPhxGlass{};
  ok(api.CreateMaterial(&phxGlassMatInfo, &matPhxGlass), "matPhxGlass");

  // Open-top room (so bright blue sky illuminates and reflects cleanly) + checkered floor.
  Batch floorBatch, backBatch, leftBatch, rightBatch;
  for (int ix = -4; ix < 4; ++ix) {
    for (int iz = -4; iz < 4; ++iz) {
      const bool odd = ((ix + iz) & 1) != 0;
      floorBatch.quad({float(ix) * 1.5f + 0.75f, -1.5f, float(iz) * 1.5f + 0.75f}, {0.75f, 0, 0}, {0, 0, -0.75f},
                      odd ? packColor(0.9f, 0.85f, 0.75f) : packColor(0.35f, 0.35f, 0.4f));
    }
  }
  backBatch.quad({0, 2.5f, 6.0f}, {6.0f, 0, 0}, {0, 4.0f, 0}, 0xffffffff);
  leftBatch.quad({-6.0f, 2.5f, 0}, {0, 0, 6.0f}, {0, 4.0f, 0}, 0xffffffff);
  rightBatch.quad({6.0f, 2.5f, 0}, {0, 0, -6.0f}, {0, 4.0f, 0}, 0xffffffff);
  const auto meshFloor = createMesh(floorBatch, matSand);
  const auto meshBack = createMesh(backBatch, matWhite);
  const auto meshLeft = createMesh(leftBatch, matRed);
  const auto meshRight = createMesh(rightBatch, matGreen);

  Batch sphereBatch;
  sphereBatch.sphere({0, 0.0f, 2.2f}, 1.35f, 32, 48);
  const auto meshRefractSphere = createMesh(sphereBatch, matRefractGlass);
  const auto meshThickSphere = createMesh(sphereBatch, matThickGlass);
  const auto meshPhxGlassSphere = createMesh(sphereBatch, matPhxGlass);

  Batch waterBatch;
  waterBatch.quad({0, -0.3f, 2.5f}, {5.8f, 0, 0}, {0, 0, -5.8f}, 0xffffffff);
  const auto meshWater = createMesh(waterBatch, matWater);

  // Sun + 2 local sphere lights.
  remixapi_LightInfoDistantEXT distant{};
  distant.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DISTANT_EXT;
  distant.direction = {0.35f, -0.82f, 0.45f};
  distant.angularDiameterDegrees = 1.5f;
  remixapi_LightInfo sunInfo{};
  sunInfo.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO;
  sunInfo.pNext = &distant;
  sunInfo.hash = nextId++;
  sunInfo.radiance = {3.2f, 2.9f, 2.5f};
  remixapi_LightHandle sun{};
  ok(api.CreateLight(&sunInfo, &sun), "sun");

  std::vector<remixapi_LightHandle> lights;
  for (int i = 0; i < 2; ++i) {
    remixapi_LightInfoSphereEXT sp{};
    sp.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_SPHERE_EXT;
    sp.position = {i == 0 ? -2.8f : 2.8f, 2.2f, 2.5f};
    sp.radius = 0.25f;
    remixapi_LightInfo li{};
    li.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO;
    li.pNext = &sp;
    li.hash = nextId++;
    li.radiance = i == 0 ? remixapi_Float3D{24.f, 16.f, 10.f} : remixapi_Float3D{12.f, 18.f, 28.f};
    remixapi_LightHandle h{};
    ok(api.CreateLight(&li, &h), "localLight");
    lights.push_back(h);
  }

  remixapi_CameraEnvironmentEXT env{};
  env.sType = REMIXAPI_STRUCT_TYPE_CAMERA_ENVIRONMENT_EXT;
  env.enabled = 1;
  env.radiance = {0.35f, 0.55f, 0.90f};
  remixapi_CameraTemporalEXT epoch{};
  epoch.sType = REMIXAPI_STRUCT_TYPE_CAMERA_TEMPORAL_EXT;
  epoch.worldEpoch = 1;
  epoch.pNext = &env;

  auto drawInst = [&](remixapi_MeshHandle m, uint64_t id, bool blended, uint32_t alphaByte = 255) {
    remixapi_InstanceIdentityEXT ident{};
    ident.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
    ident.instanceId = id;
    ident.rasterVisible = 1;
    remixapi_InstanceInfoBlendEXT blend{};
    blend.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT;
    blend.pNext = &ident;
    blend.alphaTestCompareOp = 7;
    blend.alphaBlendEnabled = blended ? 1 : 0;
    if (blended) {
      blend.srcColorBlendFactor = blend.srcAlphaBlendFactor = 6; // SRC_ALPHA
      blend.dstColorBlendFactor = blend.dstAlphaBlendFactor = 7; // ONE_MINUS_SRC_ALPHA
      blend.writeMask = 15;
      if (alphaByte < 255) {
        blend.textureAlphaOperation = 1;  // select arg1
        blend.textureAlphaArg1Source = 3; // tFactor
        blend.tFactor = (alphaByte << 24) | 0x00ffffffu;
      }
    }
    remixapi_InstanceInfo inst{};
    inst.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
    inst.pNext = &blend;
    inst.mesh = m;
    inst.doubleSided = 1;
    for (int i = 0; i < 3; ++i)
      inst.transform.matrix[i][i] = 1;
    ok(api.DrawInstance(&inst), "DrawInstance");
  };

  struct SceneSpec {
    const char *name;
    remixapi_MeshHandle translucentMesh;
    V3 eye;
    V3 target;
    uint32_t alphaByte;
  };
  const SceneSpec scenes[] = {
      {"refract_sphere", meshRefractSphere, {0.f, 0.1f, 0.2f}, {0.f, 0.f, 2.2f}, 255},
      {"thick_sphere", meshThickSphere, {0.f, 0.1f, 0.2f}, {0.f, 0.f, 2.2f}, 255},
      {"phx_glass_sphere", meshPhxGlassSphere, {0.f, 0.1f, 0.2f}, {0.f, 0.f, 2.2f}, 52},
      {"source_water", meshWater, {0.f, 1.4f, -1.8f}, {0.f, -0.6f, 2.6f}, 255},
  };

  for (const auto &sc : scenes) {
    auto submit = [&] {
      ok(api.PumpEvents(), "PumpEvents");
      const V3 fwd = normalize(sc.target - sc.eye);
      const V3 right = normalize(cross({0, 1, 0}, fwd));
      const V3 up = cross(fwd, right);
      remixapi_CameraInfoParameterizedEXT params{};
      params.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO_PARAMETERIZED_EXT;
      params.pNext = &epoch;
      params.position = {sc.eye.x, sc.eye.y, sc.eye.z};
      params.forward = {fwd.x, fwd.y, fwd.z};
      params.up = {up.x, up.y, up.z};
      params.right = {right.x, right.y, right.z};
      params.fovYInDegrees = 65.f;
      params.aspect = float(width) / float(height);
      params.nearPlane = 0.05f;
      params.farPlane = 100.f;
      remixapi_CameraInfo cam{};
      cam.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO;
      cam.pNext = &params;
      cam.type = REMIXAPI_CAMERA_TYPE_WORLD;
      ok(api.SetupCamera(&cam), "SetupCamera");
      ok(api.DrawLightInstance(sun), "sun");
      for (auto l : lights)
        ok(api.DrawLightInstance(l), "local");
      drawInst(meshFloor, 1, false);
      drawInst(meshBack, 2, false);
      drawInst(meshLeft, 3, false);
      drawInst(meshRight, 4, false);
      drawInst(sc.translucentMesh, 10, true, sc.alphaByte);
      ok(api.Present(nullptr), "Present");
    };
    auto prepared = remix::test::preparedFrame(submit);

    // Capture accumulated reference first.
    ++epoch.worldEpoch;
    config("upscaler", "off");
    config("denoiser", "off");
    config("accumulate", "1");
    config("samples", "8");
    for (uint32_t i = 0; i < 64; ++i)
      prepared();
    const auto refShot = (outputDir / (std::string(sc.name) + "_ref.png")).string();
    ok(remix::test::requestScreenshot(api, refShot.c_str(), submit), "ref shot");

    // Measure translucentPsr = 0 vs 1 under DLSS-RR / auto.
    config("accumulate", "0");
    config("samples", "1");
    config("denoiser", "reblur-sh");
    config("taa", "1");
    config("dlssRayReconstruction", "1");
    config("upscaler", "auto");
    config("translucentIndirect", "1");

    for (int psr = 0; psr <= 1; ++psr) {
      config("translucentPsr", psr ? "1" : "0");
      ++epoch.worldEpoch;
      auto ready = remix::test::preparedFrame(submit);
      for (uint32_t i = 0; i < warmup; ++i)
        ready();

      Stats gpuFrame;
      std::map<std::string, Stats> passes;
      std::vector<std::string> order;
      uint64_t lastFrame = 0;
      uint32_t measured = 0;
      const auto t0 = std::chrono::steady_clock::now();
      for (uint32_t i = 0; i < frames; ++i) {
        submit();
        std::lock_guard lock(remix::api::g_apiMutex);
        const auto &timings = remix::api::g_runtime.gpuPassTimings();
        if (!timings.available || timings.frame == lastFrame)
          continue;
        lastFrame = timings.frame;
        ++measured;
        gpuFrame.add(timings.frameMilliseconds);
        std::map<std::string, double> self;
        for (const auto &p : timings.passes)
          self[p.name] += p.selfMilliseconds;
        for (const auto &[name, ms] : self) {
          if (!passes.count(name))
            order.push_back(name);
          passes[name].add(ms);
        }
      }
      const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
      remixapi_ReconstructionDiagnosticsEXT recon{};
      recon.structSize = sizeof(recon);
      ok(remixapi_GetReconstructionDiagnosticsEXT(&recon), "recon");
      std::printf(
          "\n=== %s | translucentPsr=%d | backend=%u | %.1f FPS | GPU mean=%.3f ms median=%.3f ms (%u frames) ===\n",
          sc.name, psr, recon.activeBackend, double(frames) / secs, gpuFrame.mean(), gpuFrame.median(), measured);
      std::stable_sort(order.begin(), order.end(), [&](const auto &a, const auto &b) {
        return passes[a].mean() * double(passes[a].samples.size()) >
               passes[b].mean() * double(passes[b].samples.size());
      });
      for (const auto &name : order) {
        const auto &s = passes[name];
        const double m = s.mean() * double(s.samples.size()) / double(std::max(1u, measured));
        if (m >= 0.02)
          std::printf("  %-52s %7.3f ms\n", name.c_str(), m);
      }
      std::fflush(stdout);
      const auto shot = (outputDir / (std::string(sc.name) + (psr ? "_psr1.png" : "_psr0.png"))).string();
      ok(remix::test::requestScreenshot(api, shot.c_str(), submit), "shot");
    }
  }

  ok(api.Shutdown(), "Shutdown");
  return 0;
}
