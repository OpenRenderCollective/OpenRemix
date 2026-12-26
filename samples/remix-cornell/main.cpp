// A Cornell box through the public SDK: white floor, ceiling and back wall, a red
// left and a green right wall, two white blocks and an emissive ceiling panel as
// the only light. Path traced with accumulation by default.
//
// usage: remix-cornell-sample [LIBRARY] [FRAMES] [BACKEND] [SCREENSHOT.png]
//   FRAMES 0 runs until the window closes; BACKEND is pathtrace (default) or raster;
//   SCREENSHOT (an absolute path) saves the last of FRAMES presented frames.
// EXPLODE=N: an explosion (remix_physics_ext.h) on the floor at frame N, its
// statistics printed each 10 frames after it.
// FIRE=1: a fire that goes on burning on the floor, statistics each 60 frames.
// PASSES=N: the GPU passes' mean times over the last N frames.
#include <remix/remix_c.h>
#include <remix/remix_native_ext.h>
#include <remix/remix_physics_ext.h>
#if !defined(_WIN32)
#include <dlfcn.h>
#endif

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace {
  remixapi_Interface api = {};
  remixapi_ErrorCode status = REMIXAPI_ERROR_CODE_SUCCESS;
  bool check(remixapi_ErrorCode result, const char *what) {
    if (result && !status) {
      std::fprintf(stderr, "%s failed: 0x%x\n", what, unsigned(result));
      status = result;
    }
    return !result;
  }

  struct Vec3 {
    float x, y, z;
  };
  Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
  Vec3 operator*(Vec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
  Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
  Vec3 normalize(Vec3 v) { return v * (1 / std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z)); }

  // Quads (corners in order around the face) with flat normals.
  struct Geometry {
    std::vector<remixapi_HardcodedVertex> vertices;
    std::vector<uint32_t> indices;
    void quad(Vec3 a, Vec3 b, Vec3 c, Vec3 d) {
      const Vec3 n = normalize(cross(b - a, c - a));
      const auto base = uint32_t(vertices.size());
      const Vec3 corners[4] = {a, b, c, d};
      const float uv[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
      for (int i = 0; i < 4; ++i) {
        remixapi_HardcodedVertex v = {};
        v.position[0] = corners[i].x;
        v.position[1] = corners[i].y;
        v.position[2] = corners[i].z;
        v.normal[0] = n.x;
        v.normal[1] = n.y;
        v.normal[2] = n.z;
        v.texcoord[0] = uv[i][0];
        v.texcoord[1] = uv[i][1];
        v.color = 0xffffffff;
        vertices.push_back(v);
      }
      for (uint32_t i : {0u, 1u, 2u, 0u, 2u, 3u})
        indices.push_back(base + i);
    }
    // An axis-aligned block on the floor, turned about its vertical axis.
    void block(Vec3 center, float width, float depth, float height, float degrees) {
      const float angle = degrees * 3.14159265f / 180, c = std::cos(angle), s = std::sin(angle);
      auto at = [&](float x, float y, float z) {
        return Vec3{center.x + x * c - z * s, center.y + y, center.z + x * s + z * c};
      };
      const float w = width / 2, d = depth / 2;
      const Vec3 p[8] = {at(-w, 0, -d),      at(w, 0, -d),      at(w, 0, d),      at(-w, 0, d),
                         at(-w, height, -d), at(w, height, -d), at(w, height, d), at(-w, height, d)};
      quad(p[4], p[5], p[6], p[7]); // top
      quad(p[0], p[1], p[5], p[4]); // front
      quad(p[1], p[2], p[6], p[5]); // right
      quad(p[2], p[3], p[7], p[6]); // back
      quad(p[3], p[0], p[4], p[7]); // left
    }
  };

  remixapi_MaterialHandle material(uint64_t hash, Vec3 albedo, Vec3 emission = {}, float intensity = 0) {
    remixapi_MaterialInfoOpaqueEXT opaque = {};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.albedoConstant = {albedo.x, albedo.y, albedo.z};
    opaque.opacityConstant = 1;
    opaque.roughnessConstant = 1;
    opaque.alphaTestType = 7; // always
    remixapi_MaterialInfo info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    info.pNext = &opaque;
    info.hash = hash;
    info.emissiveIntensity = intensity;
    info.emissiveColorConstant = {emission.x, emission.y, emission.z};
    remixapi_MaterialHandle handle = nullptr;
    check(api.CreateMaterial(&info, &handle), "CreateMaterial");
    return handle;
  }

  remixapi_MeshHandle mesh(uint64_t hash, const Geometry &geometry, remixapi_MaterialHandle material) {
    remixapi_MeshInfoSurfaceTriangles surface = {};
    surface.vertices_values = geometry.vertices.data();
    surface.vertices_count = geometry.vertices.size();
    surface.indices_values = geometry.indices.data();
    surface.indices_count = geometry.indices.size();
    surface.material = material;
    remixapi_MeshInfo info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
    info.hash = hash;
    info.surfaces_count = 1;
    info.surfaces_values = &surface;
    remixapi_MeshHandle handle = nullptr;
    check(api.CreateMeshBatched(&info, &handle), "CreateMesh");
    return handle;
  }
} // namespace

int main(int argc, char **argv) {
#if defined(_WIN32)
  const std::filesystem::path libraryPathName = argc > 1 ? argv[1] : "remix.dll";
  const wchar_t *libraryPath = libraryPathName.c_str();
#elif defined(__APPLE__)
  const char *libraryPath = argc > 1 ? argv[1] : "libremix.0.dylib";
#else
  const char *libraryPath = argc > 1 ? argv[1] : "libremix.so.0";
#endif
  const unsigned maxFrames = argc > 2 ? unsigned(std::strtoul(argv[2], nullptr, 10)) : 0;
  const char *backend = argc > 3 ? argv[3] : "pathtrace";
  const char *screenshot = argc > 4 && maxFrames ? argv[4] : nullptr;
  remixapi_HMODULE library = nullptr;
  if (remixapi_lib_loadRemixDllAndInitialize(libraryPath, &api, &library)) {
    std::fprintf(stderr, "Remix load failed: %s\n", argc > 1 ? argv[1] : "default library");
    return 1;
  }
  remixapi_StartupInfo startup = {};
  startup.sType = REMIXAPI_STRUCT_TYPE_STARTUP_INFO;
#if !defined(_WIN32)
  startup.windowTitle = "Remix Cornell Box";
  startup.windowWidth = startup.windowHeight = 900;
  // WINDOW=WxH: the window size in points (a scaled display's drawable is larger).
  if (const char *window = std::getenv("WINDOW"))
    std::sscanf(window, "%ux%u", &startup.windowWidth, &startup.windowHeight);
#endif
  check(api.Startup(&startup), "Startup");
  if (!status) {
    const auto selected = api.SetConfigVariable("rtx.native.backend", backend);
    if (selected == REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE)
      std::fprintf(stderr, "Path tracing unavailable; rasterizing\n");
    else
      check(selected, "Select backend");
    // A converging reference image: accumulation and a few bounces; the
    // emissive panel is the only light.
    // ACCUMULATE=0 shows the real-time denoised image (NRD, TAA, SHARC) instead.
    const char *accumulate = std::getenv("ACCUMULATE");
    api.SetConfigVariable("rtx.native.pathtrace.accumulate", accumulate ? accumulate : "1");
    api.SetConfigVariable("rtx.native.pathtrace.bounces", "4");
    api.SetConfigVariable("rtx.native.pathtrace.emissiveLights", "1");
    api.SetConfigVariable("rtx.native.pathtrace.overrideLight", "0");
    // SETTINGS=key=value,...: settings for a test run, over the profile's (as remix-sponza).
    if (const char *settings = std::getenv("SETTINGS")) {
      std::string list = settings;
      for (size_t begin = 0; begin < list.size();) {
        const size_t end = std::min(list.find(',', begin), list.size());
        const std::string pair = list.substr(begin, end - begin);
        if (const size_t equals = pair.find('=');
            equals != std::string::npos &&
            api.SetConfigVariable(pair.substr(0, equals).c_str(), pair.substr(equals + 1).c_str()))
          std::fprintf(stderr, "Setting rejected: %s\n", pair.c_str());
        begin = end + 1;
      }
    }
  }

  // The box spans x -1..1, y -1..1, z 0..2, open towards the camera at z 0.
  std::vector<std::pair<remixapi_MeshHandle, bool>> meshes;
  if (!status) {
    const auto white = material(0xc0, {.73f, .73f, .73f});
    const auto red = material(0xc1, {.63f, .065f, .05f});
    const auto green = material(0xc2, {.14f, .45f, .091f});
    const auto light = material(0xc3, {.78f, .78f, .78f}, {1, .85f, .63f}, 15);
    Geometry walls, left, right, blocks, panel;
    walls.quad({-1, -1, 0}, {1, -1, 0}, {1, -1, 2}, {-1, -1, 2}); // floor
    walls.quad({-1, 1, 2}, {1, 1, 2}, {1, 1, 0}, {-1, 1, 0});     // ceiling
    walls.quad({-1, -1, 2}, {1, -1, 2}, {1, 1, 2}, {-1, 1, 2});   // back
    left.quad({-1, -1, 0}, {-1, -1, 2}, {-1, 1, 2}, {-1, 1, 0});
    right.quad({1, -1, 2}, {1, -1, 0}, {1, 1, 0}, {1, 1, 2});
    blocks.block({-.33f, -1, 1.3f}, .6f, .6f, 1.2f, 17); // tall
    blocks.block({.35f, -1, .65f}, .6f, .6f, .6f, -18);  // short
    // Just below the ceiling, so it never coincides with it.
    panel.quad({-.25f, .995f, .75f}, {.25f, .995f, .75f}, {.25f, .995f, 1.25f}, {-.25f, .995f, 1.25f});
    meshes = {{mesh(0xd0, walls, white), true},
              {mesh(0xd1, left, red), true},
              {mesh(0xd2, right, green), true},
              {mesh(0xd3, blocks, white), true},
              {mesh(0xd4, panel, light), true}};
  }
  // WATER=1: the box flooded, and a block bobbing about in it (WATER=0: still).
  remixapi_MeshHandle float_ = nullptr;
  const char *water = std::getenv("WATER");
  if (!status && water) {
    remixapi_MaterialNormalEncodingEXT encoding = {};
    encoding.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_NORMAL_ENCODING_EXT;
    encoding.encoding = 5;
    remixapi_MaterialTranslucentFogEXT fade = {};
    fade.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_TRANSLUCENT_FOG_EXT;
    fade.pNext = &encoding;
    fade.fogEnd = 4;
    fade.refractTint = {1, 1, 1};
    remixapi_MaterialInfoTranslucentEXT translucent = {};
    translucent.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
    translucent.pNext = &fade;
    translucent.refractiveIndex = 1.333f;
    translucent.transmittanceColor = {.05f, .18f, .2f};
    translucent.transmittanceMeasurementDistance = 4;
    remixapi_MaterialInfo info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    info.pNext = &translucent;
    info.hash = 0xc5;
    remixapi_MaterialHandle surface = nullptr;
    check(api.CreateMaterial(&info, &surface), "CreateMaterial (water)");
    Geometry sheet, box;
    sheet.quad({-1, -.55f, 2}, {1, -.55f, 2}, {1, -.55f, 0}, {-1, -.55f, 0});
    box.block({0, -.12f, 0}, .24f, .24f, .24f, 0);
    box.quad({-.12f, -.12f, .12f}, {.12f, -.12f, .12f}, {.12f, -.12f, -.12f}, {-.12f, -.12f, -.12f});
    meshes.push_back({mesh(0xd5, sheet, surface), true});
    float_ = mesh(0xd6, box, material(0xc6, {.7f, .4f, .1f}));
  }
  unsigned drawn = 0;
  if (!status)
#if defined(__APPLE__)
    std::fprintf(stderr, "Cmd+X: settings panel (the runtime's shortcut; set it in the panel's header)\n");
#else
    std::fprintf(stderr, "Alt+X: settings panel (the runtime's shortcut; set it in the panel's header)\n");
#endif

  // One frame: camera, instances and presentation (with the capture request).
  auto drawFrame = [&](const remixapi_WindowState &state, bool capture = false) {
    // Left-handed camera (right +X, up +Y, forward +Z) looking into the box.
    remixapi_CameraInfoParameterizedEXT parameters = {};
    parameters.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO_PARAMETERIZED_EXT;
    parameters.position = {0, 0, -2.75f};
    parameters.forward = {0, 0, 1};
    parameters.up = {0, 1, 0};
    parameters.right = {1, 0, 0};
    // EYE=height,pitch,distance: another view (degrees down).
    if (const char *eye = std::getenv("EYE")) {
      float height = 0, pitch = 0, distance = 2.75f;
      std::sscanf(eye, "%f,%f,%f", &height, &pitch, &distance);
      const float c = std::cos(pitch * 3.14159265f / 180), d = std::sin(pitch * 3.14159265f / 180);
      parameters.position = {0, height, -distance};
      parameters.forward = {0, -d, c};
      parameters.up = {0, c, d};
    }
    parameters.aspect = state.drawableHeight ? float(state.drawableWidth) / state.drawableHeight : 1;
    parameters.fovYInDegrees = 40;
    parameters.nearPlane = .05f;
    parameters.farPlane = 100;
    remixapi_CameraInfo camera = {};
    camera.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO;
    camera.pNext = &parameters;
    check(api.SetupCamera(&camera), "SetupCamera");
    for (size_t i = 0; i < meshes.size(); ++i) {
      const auto &[handle, doubleSided] = meshes[i];
      // Static instances: the radiance cache (SHARC) caches static receivers.
      remixapi_InstanceIdentityEXT identity = {};
      identity.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
      identity.instanceId = i + 1;
      identity.classification = 0;
      identity.rasterVisible = true;
      remixapi_InstanceInfo instance = {};
      instance.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
      instance.pNext = &identity;
      instance.mesh = handle;
      // Walls are seen from inside: double-sided, as in the classic scene.
      instance.doubleSided = doubleSided;
      instance.transform.matrix[0][0] = instance.transform.matrix[1][1] = instance.transform.matrix[2][2] = 1;
      check(api.DrawInstance(&instance), "DrawInstance");
    }
    if (float_) {
      remixapi_InstanceIdentityEXT identity = {};
      identity.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
      identity.instanceId = 1000;
      identity.classification = 1;
      identity.rasterVisible = true;
      remixapi_InstanceInfo instance = {};
      instance.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
      instance.pNext = &identity;
      instance.mesh = float_;
      auto &m = instance.transform.matrix;
      m[0][0] = m[1][1] = m[2][2] = 1;
      const float t = std::atoi(water) ? float(drawn) * .004f : 0;
      m[0][3] = .6f * std::sin(t);
      m[1][3] = -.55f + .03f * std::sin(t * 9);
      m[2][3] = .3f + .15f * std::cos(t * 1.7f);
      check(api.DrawInstance(&instance), "DrawInstance (float)");
    }
    ++drawn;
    if (capture)
      check(api.RequestPresentedScreenshot(screenshot), "RequestPresentedScreenshot");
    if (!status)
      check(api.Present(nullptr), "Present");
  };
  const char *explodeAt = std::getenv("EXPLODE");
  const long explodeFrame = explodeAt ? std::strtol(explodeAt, nullptr, 10) : -1;
#if defined(_WIN32)
  const auto explode =
      reinterpret_cast<PFN_remixapi_CreateExplosionEXT>(GetProcAddress(library, "remixapi_CreateExplosionEXT"));
  const auto physicsOf = reinterpret_cast<PFN_remixapi_GetPhysicsStatisticsEXT>(
      GetProcAddress(library, "remixapi_GetPhysicsStatisticsEXT"));
#else
  const auto explode = reinterpret_cast<PFN_remixapi_CreateExplosionEXT>(dlsym(library, "remixapi_CreateExplosionEXT"));
  const auto physicsOf =
      reinterpret_cast<PFN_remixapi_GetPhysicsStatisticsEXT>(dlsym(library, "remixapi_GetPhysicsStatisticsEXT"));
#endif
  const bool fire = std::getenv("FIRE") != nullptr;
#if defined(_WIN32)
  const auto capabilitiesOf = reinterpret_cast<PFN_remixapi_GetPhysicsCapabilitiesEXT>(
      GetProcAddress(library, "remixapi_GetPhysicsCapabilitiesEXT"));
#else
  const auto capabilitiesOf =
      reinterpret_cast<PFN_remixapi_GetPhysicsCapabilitiesEXT>(dlsym(library, "remixapi_GetPhysicsCapabilitiesEXT"));
#endif
  if (capabilitiesOf && (fire || explodeFrame >= 0)) {
    remixapi_PhysicsCapabilitiesEXT capabilities = {};
    capabilities.sType = REMIXAPI_STRUCT_TYPE_PHYSICS_CAPABILITIES_EXT;
    capabilitiesOf(&capabilities); // the simulations start now
  }
#if defined(_WIN32)
  const auto emit =
      reinterpret_cast<PFN_remixapi_EmitVolumeSourcesEXT>(GetProcAddress(library, "remixapi_EmitVolumeSourcesEXT"));
#else
  const auto emit =
      reinterpret_cast<PFN_remixapi_EmitVolumeSourcesEXT>(dlsym(library, "remixapi_EmitVolumeSourcesEXT"));
#endif
  const unsigned timed = std::getenv("PASSES") ? unsigned(std::strtoul(std::getenv("PASSES"), nullptr, 10)) : 0;
#if defined(_WIN32)
  const auto timingsOf =
      reinterpret_cast<PFN_remixapi_GetGpuPassTimingsEXT>(GetProcAddress(library, "remixapi_GetGpuPassTimingsEXT"));
#else
  const auto timingsOf =
      reinterpret_cast<PFN_remixapi_GetGpuPassTimingsEXT>(dlsym(library, "remixapi_GetGpuPassTimingsEXT"));
#endif
  std::map<std::string, std::pair<double, unsigned>> passes; // milliseconds, frames
  if (timed)
    api.SetConfigVariable("rtx.native.gpuPassTimers", "1");
  for (unsigned frame = 0; !status && (!maxFrames || frame < maxFrames); ++frame) {
    if (!check(api.PumpEvents(), "PumpEvents"))
      break;
    // BURST=n,k: n explosions, k frames apart, side by side (one: EXPLODE alone).
    static const auto burst = [] {
      std::pair<long, long> b{1, 1};
      if (const char *v = std::getenv("BURST"))
        std::sscanf(v, "%ld,%ld", &b.first, &b.second);
      return b;
    }();
    const long since = long(frame) - explodeFrame, shot = since / std::max(burst.second, 1L);
    if (explode && explodeFrame >= 0 && since >= 0 && since % std::max(burst.second, 1L) == 0 && shot < burst.first) {
      remixapi_ExplosionInfoEXT info = {};
      info.sType = REMIXAPI_STRUCT_TYPE_EXPLOSION_INFO_EXT;
      info.position = {-.45f + .3f * float(shot % 4), -.75f, .45f - .25f * float(shot / 4 % 3)};
      info.radius = std::getenv("RADIUS") ? float(std::atof(std::getenv("RADIUS"))) : .45f;
      info.energy = 1;
      info.smoke = 1;
      check(explode(&info, nullptr), "CreateExplosionEXT");
    }
    if (emit && fire) {
      remixapi_VolumeSourceEXT source = {};
      source.sType = REMIXAPI_STRUCT_TYPE_VOLUME_SOURCE_EXT;
      source.flags = REMIXAPI_VOLUME_SOURCE_FLAME_EXT;
      source.position = {-.35f, -.85f, .5f};
      source.radius = .18f;
      source.density = 1;
      source.group = 1;
      check(emit(&source, 1), "EmitVolumeSourcesEXT");
    }
    if (physicsOf && ((explodeFrame >= 0 && long(frame) >= explodeFrame && (frame - explodeFrame) % 10 == 0) ||
                      (fire && frame % 60 == 0))) {
      remixapi_PhysicsStatisticsEXT physics = {};
      physics.structSize = sizeof(physics);
      if (!physicsOf(&physics))
        std::fprintf(stderr, "physics frame %u: flags %u live %u blocks %u volume %u B latency %u sim %.2f ms\n", frame,
                     physics.flags, physics.explosions, physics.activeBlocks, physics.volumeBytes,
                     physics.latencyFrames, physics.simulateMilliseconds);
    }
    remixapi_WindowState state = {};
    if (!check(api.GetWindowState(&state), "GetWindowState") || state.closeRequested)
      break;
    drawFrame(state, screenshot && frame + 1 == maxFrames);
    // PASSES=N: the GPU passes' mean times over the last N frames.
    if (timingsOf && maxFrames - frame <= timed) {
      static remixapi_GpuPassTimingsEXT timings;
      timings = {};
      timings.structSize = sizeof(timings);
      if (!timingsOf(&timings) && timings.available) {
        for (uint32_t i = 0; i < timings.passCount; ++i) {
          auto &[sum, count] = passes[timings.passes[i].name];
          sum += timings.passes[i].milliseconds, ++count;
        }
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(state.drawableWidth ? 1 : 50));
  }
  for (const auto &[label, pass] : passes)
    std::fprintf(stderr, "pass %-48s %.3f ms in %u frames\n", label.c_str(), pass.first / pass.second, pass.second);
  // The capture is written once a presented frame completes; frames the
  // window system did not present (an occluded window) leave it pending.
  for (unsigned extra = 0; screenshot && !status && extra < 600 && !std::filesystem::exists(screenshot); ++extra) {
    check(api.PumpEvents(), "PumpEvents");
    remixapi_WindowState state = {};
    check(api.GetWindowState(&state), "GetWindowState");
    drawFrame(state);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  const auto shutdown = remixapi_lib_shutdownAndUnloadRemixDll(&api, library);
  if (status || shutdown) {
    std::fprintf(stderr, "Remix runtime failed: 0x%x, shutdown: 0x%x\n", unsigned(status), unsigned(shutdown));
    return 1;
  }
  return 0;
}
