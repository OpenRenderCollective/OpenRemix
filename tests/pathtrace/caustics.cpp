// The sun through a glass ball, by the caustic maps (pathtrace/caustics.cpp):
// an orthographic camera looks along +z at a floor, the ball behind the eye.
#include "runtime/prepared.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <remix/remix_native_ext.h>
#include <string>
#include <vector>

namespace {
  constexpr int width = 256, height = 128;
  void require(bool value, const char *message) {
    if (!value) {
      std::fprintf(stderr, "%s\n", message);
      std::exit(1);
    }
  }
  // Reports a wrong measurement and goes on: the run fails at its end.
  bool failed = false;
  void check(bool value, const char *message) {
    if (!value)
      std::printf("FAILED: %s\n", message), failed = true;
  }
  void ok(remixapi_ErrorCode result) { require(!result, "Caustics test API failure"); }
  void environment(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    *value ? setenv(name, value, 1) : unsetenv(name);
#endif
  }
} // namespace

int main(int argc, char **argv) {
  require(argc == 2, "Supply capture directory");
  std::setvbuf(stdout, nullptr, _IONBF, 0); // the numbers of a failed run too
  const auto directory = std::filesystem::absolute(argv[1]);
  std::filesystem::create_directories(directory);
  remixapi_Interface api{};
  remixapi_InitializeLibraryInfo init{};
  init.sType = REMIXAPI_STRUCT_TYPE_INITIALIZE_LIBRARY_INFO;
  init.version = REMIXAPI_VERSION_MAKE(0, 1003, 0);
  ok(remixapi_InitializeLibrary(&init, &api));
  remixapi_StartupInfo startup{};
  startup.sType = REMIXAPI_STRUCT_TYPE_STARTUP_INFO;
#if !defined(_WIN32)
  startup.windowWidth = width;
  startup.windowHeight = height;
#endif
  ok(api.Startup(&startup));
  auto set = [&](const char *key, const char *value) { ok(api.SetConfigVariable(key, value)); };
  auto trace = [&](const char *key, const char *value) {
    set((std::string("rtx.native.pathtrace.") + key).c_str(), value);
  };
  set("rtx.native.hdr", "0");
  set("rtx.native.asyncPresent", "0");
  set("rtx.native.lowLatency", "0");
  set("rtx.native.gpuPassTimers", "1");
  int windowCount = 0;
  SDL_Window **windows = SDL_GetWindows(&windowCount);
  require(windowCount > 0 && windows, "Caustics test window");
  const bool benchmark = std::getenv("REMIX_TEST_CAUSTICS_BENCHMARK");
  SDL_SetWindowSize(windows[0], benchmark ? 1920 : width, benchmark ? 1080 : height);
  SDL_free(windows);
  trace("autoExposure", "0");
  trace("bloom", "0");
  trace("taa", "0"); // it averages compressed colours: the brightest light would not add up
  trace("upscaler", "off");
  trace("sceneScale", "1");
  remixapi_BackendCapabilitiesEXT caps{};
  caps.structSize = sizeof(caps);
  ok(remixapi_GetBackendCapabilitiesEXT(&caps));
  if (!(caps.supportedBackends & 2)) {
    std::printf("Caustics unavailable: %s\n", caps.unavailableReason);
    ok(api.Shutdown());
    return 77;
  }
  set("rtx.native.backend", "pathtrace");
  trace("bounces", benchmark ? "2" : "0");

  uint64_t next = 100;
  auto material = [&](void *extension) {
    remixapi_MaterialInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    info.pNext = extension;
    info.hash = next++;
    remixapi_MaterialHandle handle{};
    ok(api.CreateMaterial(&info, &handle));
    return handle;
  };
  remixapi_MaterialInfoOpaqueEXT opaque{};
  opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
  opaque.albedoConstant = {.5f, .5f, .5f};
  opaque.opacityConstant = 1;
  opaque.roughnessConstant = 1;
  opaque.alphaTestType = 7;
  const auto white = material(&opaque);
  auto glassMaterial = [&](bool thin) {
    remixapi_MaterialInfoTranslucentEXT glass{};
    glass.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
    glass.refractiveIndex = 1.5f;
    glass.transmittanceColor = {1, 1, 1};
    glass.transmittanceMeasurementDistance = thin ? .01f : 1.f;
    glass.thinWallThickness_hasvalue = thin;
    glass.thinWallThickness_value = .01f;
    return material(&glass);
  };
  const auto body = glassMaterial(false), sheet = glassMaterial(true), water = glassMaterial(false);
  opaque.albedoConstant = {1, 1, 1};
  opaque.metallicConstant = 1;
  opaque.roughnessConstant = .02f;
  const auto metal = material(&opaque);
  opaque.roughnessConstant = .8f;
  const auto roughMetal = material(&opaque);
  auto mesh = [&](std::vector<remixapi_HardcodedVertex> vertices, std::vector<uint32_t> indices,
                  remixapi_MaterialHandle mat) {
    remixapi_MeshInfoSurfaceTriangles surface{};
    surface.vertices_values = vertices.data();
    surface.vertices_count = vertices.size();
    surface.indices_values = indices.data();
    surface.indices_count = indices.size();
    surface.material = mat;
    remixapi_MeshInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
    info.hash = next++;
    info.surfaces_values = &surface;
    info.surfaces_count = 1;
    remixapi_MeshHandle handle{};
    ok(api.CreateMesh(&info, &handle));
    return handle;
  };
  auto quad = [&](float x0, float x1, float y0, float y1) {
    std::vector<remixapi_HardcodedVertex> v(4);
    for (int i = 0; i < 4; ++i) {
      v[i].position[0] = i == 0 || i == 3 ? x0 : x1;
      v[i].position[1] = i < 2 ? y0 : y1;
      v[i].normal[2] = -1;
      v[i].color = 0xffffffff;
    }
    return mesh(v, {0, 1, 2, 0, 2, 3}, white);
  };
  constexpr float radius = .4f, pi = 3.14159265f;
  auto ball = [&](remixapi_MaterialHandle mat, int rings = 48) {
    const int around = 2 * rings;
    std::vector<remixapi_HardcodedVertex> v;
    std::vector<uint32_t> indices;
    for (int i = 0; i <= rings; ++i)
      for (int j = 0; j <= around; ++j) {
        const float a = pi * float(i) / rings, b = 2 * pi * float(j % around) / around;
        const float r = i == 0 || i == rings ? 0 : std::sin(a);
        const float n[3] = {r * std::cos(b), r * std::sin(b), std::cos(a)};
        remixapi_HardcodedVertex vertex{};
        for (int c = 0; c < 3; ++c) {
          vertex.normal[c] = n[c];
          vertex.position[c] = n[c] * radius;
        }
        vertex.texcoord[0] = float(j) / around;
        vertex.texcoord[1] = float(i) / rings;
        vertex.color = 0xffffffff;
        v.push_back(vertex);
      }
    for (uint32_t i = 0; i < uint32_t(rings); ++i)
      for (uint32_t j = 0; j < uint32_t(around); ++j) {
        const uint32_t a = i * (around + 1) + j, b = a + around + 1;
        indices.insert(indices.end(), {a, b, b + 1, a, b + 1, a + 1});
      }
    return mesh(v, indices, mat);
  };
  auto face = [&](remixapi_MaterialHandle mat) {
    std::vector<remixapi_HardcodedVertex> v(4);
    for (int i = 0; i < 4; ++i) {
      v[i].position[0] = i == 0 || i == 3 ? -3.f : 3.f;
      v[i].position[1] = i < 2 ? -3.f : 3.f;
      v[i].normal[2] = -1;
      v[i].color = 0xffffffff;
    }
    return mesh(v, {0, 1, 2, 0, 2, 3}, mat);
  };
  const auto waterFace = face(water);
  // A sheet of glass upright in the water, edge on to the camera.
  auto upright = [&] {
    std::vector<remixapi_HardcodedVertex> v(4);
    for (int i = 0; i < 4; ++i) {
      v[i].position[1] = i == 0 || i == 3 ? -3.f : 3.f;
      v[i].position[2] = i < 2 ? .02f : .38f;
      v[i].normal[0] = -1;
      v[i].color = 0xffffffff;
    }
    return mesh(v, {0, 1, 2, 0, 2, 3}, sheet);
  };
  const auto tankPane = upright();
  const auto floor = quad(-4, 4, -4, 4), nearFloor = quad(-4, 4, -4, 4), farFloor = quad(-4, 4, -4, 4),
             patch = quad(-.65f, .05f, -.7f, .7f);
  const auto solidBall = ball(body), thinBall = ball(sheet), coarseBall = ball(body, 10);

  const auto metalBall = ball(metal);
  // The upper half of a ball, its inside too when the wall has a thickness.
  auto dome = [&](remixapi_MaterialHandle mat, float wall, bool twin) {
    constexpr int rings = 20, around = 80;
    std::vector<remixapi_HardcodedVertex> v;
    std::vector<uint32_t> indices;
    for (int layer = 0; layer < (wall > 0 || twin ? 2 : 1); ++layer) {
      const float r = radius - (layer ? wall : 0), side = layer ? -1.f : 1.f;
      const uint32_t first = uint32_t(v.size());
      for (int i = 0; i <= rings; ++i)
        for (int j = 0; j <= around; ++j) {
          const float a = .5f * pi * float(i) / rings, b = 2 * pi * float(j % around) / around;
          const float n[3] = {std::sin(a) * std::cos(b), std::sin(a) * std::sin(b), -std::cos(a)};
          remixapi_HardcodedVertex vertex{};
          for (int c = 0; c < 3; ++c)
            vertex.position[c] = n[c] * r, vertex.normal[c] = n[c] * side;
          vertex.color = 0xffffffff;
          v.push_back(vertex);
        }
      for (uint32_t i = 0; i < rings; ++i)
        for (uint32_t j = 0; j < around; ++j) {
          const uint32_t a = first + i * (around + 1) + j, b = a + around + 1;
          if (layer)
            indices.insert(indices.end(), {a, b, b + 1, a, b + 1, a + 1});
          else
            indices.insert(indices.end(), {a, b + 1, b, a, a + 1, b + 1});
        }
    }
    return mesh(v, indices, mat);
  };
  const auto wallDome = dome(sheet, .02f, false), twinDome = dome(sheet, 0, true), sheetDome = dome(sheet, 0, false);

  // A solid of flat faces: each a fan of corners, whose normal looks out from the middle.
  using Corner = std::array<float, 3>;
  auto solid = [&](const std::vector<std::vector<Corner>> &faces, remixapi_MaterialHandle mat) {
    std::vector<remixapi_HardcodedVertex> v;
    std::vector<uint32_t> indices;
    for (const auto &face : faces) {
      float a[3], b[3], n[3];
      for (int c = 0; c < 3; ++c)
        a[c] = face[1][c] - face[0][c], b[c] = face[2][c] - face[0][c];
      for (int c = 0; c < 3; ++c)
        n[c] = a[(c + 1) % 3] * b[(c + 2) % 3] - a[(c + 2) % 3] * b[(c + 1) % 3];
      const float side = n[0] * face[0][0] + n[1] * face[0][1] + n[2] * face[0][2];
      const float length = std::copysign(std::hypot(n[0], n[1], n[2]), side);
      const uint32_t first = uint32_t(v.size());
      for (const auto &corner : face) {
        remixapi_HardcodedVertex vertex{};
        for (int c = 0; c < 3; ++c)
          vertex.position[c] = corner[c], vertex.normal[c] = n[c] / length;
        vertex.color = 0xffffffff;
        v.push_back(vertex);
      }
      for (uint32_t i = 2; i < face.size(); ++i)
        indices.insert(indices.end(), {first, first + i - 1, first + i});
    }
    return mesh(v, indices, mat);
  };
  auto prism = [&](const std::vector<std::array<float, 2>> &outline, float half, remixapi_MaterialHandle mat) {
    std::vector<std::vector<Corner>> faces(2);
    for (size_t i = 0; i < outline.size(); ++i) {
      const auto &p = outline[i], &q = outline[(i + 1) % outline.size()];
      faces[0].push_back({p[0], -half, p[1]});
      faces[1].push_back({p[0], half, p[1]});
      faces.push_back({{p[0], -half, p[1]}, {q[0], -half, q[1]}, {q[0], half, q[1]}, {p[0], half, p[1]}});
    }
    return solid(faces, mat);
  };
  const std::vector<std::array<float, 2>> plate = {{-.01f, -.15f}, {.01f, -.15f}, {.01f, .15f}, {-.01f, .15f}};
  const auto mirror = prism(plate, .2f, metal), roughPlate = prism(plate, .2f, roughMetal);
  // Its corner to -x: light along z leaves it bent towards +x. (45 degrees: at
  // 60 the strongest dispersion keeps blue in, by total reflection.)
  const auto glassPrism = prism({{-.2f, 0}, {.1f, -.124f}, {.1f, .124f}}, .2f, body);

  remixapi_CameraEnvironmentEXT cameraEnvironment{};
  cameraEnvironment.sType = REMIXAPI_STRUCT_TYPE_CAMERA_ENVIRONMENT_EXT;
  cameraEnvironment.enabled = 1;
  remixapi_CameraTemporalEXT epoch{};
  epoch.sType = REMIXAPI_STRUCT_TYPE_CAMERA_TEMPORAL_EXT;
  epoch.worldEpoch = 1;
  epoch.pNext = &cameraEnvironment;
  remixapi_CameraInfo camera{};
  camera.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO;
  camera.pNext = &epoch;
  for (int i = 0; i < 4; ++i)
    camera.view[i][i] = camera.projection[i][i] = 1;
  auto makeSun = [&](remixapi_Float3D direction) {
    remixapi_LightInfoDistantEXT distant{};
    distant.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DISTANT_EXT;
    distant.direction = direction;
    distant.angularDiameterDegrees = .5f;
    remixapi_LightInfo light{};
    light.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO;
    light.pNext = &distant;
    light.hash = next++;
    light.radiance = {pi, pi, pi};
    remixapi_LightHandle handle{};
    ok(api.CreateLight(&light, &handle));
    return handle;
  };
  const auto above = makeSun({0, 0, 1}), slanted = makeSun({.6f, 0, .8f}), leaning = makeSun({-.6f, 0, .8f});

  std::vector<remixapi_LightHandle> drifting;
  for (int i = 0; i < 24; ++i)
    drifting.push_back(makeSun({.002f * float(i), 0, 1}));

  remixapi_LightInfoSphereEXT bulb{};
  bulb.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_SPHERE_EXT;
  bulb.position = {0, 0, -1.6f};
  bulb.radius = .02f;
  bulb.volumetricRadianceScale = 1;
  remixapi_LightInfo bulbInfo{};
  bulbInfo.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO;
  bulbInfo.pNext = &bulb;
  bulbInfo.hash = next++;
  bulbInfo.radiance = {2500, 2500, 2500};
  remixapi_LightHandle lamp{};
  ok(api.CreateLight(&bulbInfo, &lamp));
  // The same as a spot light down onto what is below it.
  bulb.shaping_hasvalue = 1;
  bulb.shaping_value = {.direction = {0, 0, 1}, .coneAngleDegrees = 12, .coneSoftness = .2f, .focusExponent = 0};
  bulbInfo.hash = next++;
  remixapi_LightHandle spot{}, also{};
  ok(api.CreateLight(&bulbInfo, &spot));

  struct Placed {
    remixapi_MeshHandle mesh;
    float x, z;
    bool dynamic;
    float y = 0, size = 1;
  };
  std::vector<Placed> scene;
  auto sun = above;
  unsigned refresh = 0;
  auto frame = remix::test::preparedFrame([&] {
    trace("emissiveSolidAngleSampling", (++refresh & 1) ? "1" : "0"); // keeps frames fresh, as in shadows.cpp
    ok(api.PumpEvents());
    ok(api.SetupCamera(&camera));
    ok(api.DrawLightInstance(sun));
    if (also)
      ok(api.DrawLightInstance(also));
    for (const auto &placed : scene) {
      remixapi_InstanceIdentityEXT identity{};
      identity.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
      identity.instanceId = reinterpret_cast<uintptr_t>(placed.mesh) + (&placed - scene.data()) * 0x100000001ull;
      identity.rasterVisible = 1;
      identity.classification = placed.dynamic;
      remixapi_InstanceInfo instance{};
      instance.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
      instance.pNext = &identity;
      instance.mesh = placed.mesh;
      instance.doubleSided = 1;
      for (int i = 0; i < 3; ++i)
        instance.transform.matrix[i][i] = placed.size;
      instance.transform.matrix[0][3] = placed.x;
      instance.transform.matrix[1][3] = placed.y;
      instance.transform.matrix[2][3] = placed.z;
      ok(api.DrawInstance(&instance));
    }
    ok(api.Present(nullptr));
  });
  if (benchmark) {
    // Median GPU times at 1080p, every frame drawn: the frame, the pass that
    // fills the maps, and the sun's shadows and lighting around it.
    auto measure = [&](const char *name, auto &&move) {
      for (int i = 0; i < 200; ++i) {
        move(i);
        frame();
      }
      std::vector<double> total, maps;
      std::map<std::string, std::vector<double>> passes;
      uint64_t last = 0;
      for (int i = 200; total.size() < 400 && i < 4000; ++i) {
        move(i);
        frame();
        remixapi_GpuPassTimingsEXT timings{};
        timings.structSize = sizeof(timings);
        ok(remixapi_GetGpuPassTimingsEXT(&timings));
        if (!timings.available || timings.frame == last || timings.passCount < 8)
          continue;
        last = timings.frame;
        double pass = 0;
        for (uint32_t k = 0; k < timings.passCount; ++k)
          passes[timings.passes[k].name].push_back(timings.passes[k].selfMilliseconds);
        for (uint32_t k = 0; k < timings.passCount; ++k)
          if (std::strstr(timings.passes[k].name, "Caustics"))
            pass += timings.passes[k].milliseconds;
        total.push_back(timings.frameMilliseconds);
        maps.push_back(pass);
      }
      require(total.size() >= 100, "Too few benchmark frames");
      auto median = [](std::vector<double> v) {
        std::sort(v.begin(), v.end());
        return v[v.size() / 2];
      };
      std::printf("BENCH %-22s frame %.3f ms, caustic pass %.4f ms, %zu frames\n", name, median(total), median(maps),
                  total.size());
      if (std::strcmp(std::getenv("REMIX_TEST_CAUSTICS_BENCHMARK"), "passes") == 0)
        for (const auto &[pass, times] : passes)
          if (median(times) > .05)
            std::printf("  %-54s %.3f\n", pass.c_str(), median(times));
    };
    // The floor drifts in every scene, so no frame is a reused image.
    auto drift = [&](int i) { scene[0].x = .1f * std::sin(float(i) * .05f); };
    for (int round = 0; round < (std::strcmp(std::getenv("REMIX_TEST_CAUSTICS_BENCHMARK"), "passes") ? 3 : 1);
         ++round) {
      scene = {{floor, 0, .2f, true}};
      measure("no glass", drift);
      scene = {{floor, 0, .2f, true}, {solidBall, 0, -.41f, true}};
      measure("one still ball", drift);
      const auto swing = [&](int i) {
        drift(i);
        scene[1].x = .4f * std::sin(float(i) * .03f);
      };
      measure("one moving ball", swing);
      scene[1].mesh = metalBall;
      measure("one moving metal ball", swing);
      scene[1].mesh = solidBall;
      trace("causticsDispersion", "1");
      measure("moving, dispersion", swing);
      trace("causticsDispersion", "0");
      scene[1].x = 0;
      trace("caustics", "0");
      measure("one ball, caustics off", drift);
      trace("caustics", "1");
      sun = lamp;
      measure("one ball, lamp", drift);
      sun = above;
    }
    ok(api.Shutdown());
    return 0;
  }
  using Image = std::vector<std::array<float, 3>>;
  auto capture = [&](const char *name, int frames) {
    for (int i = 0; i < frames; ++i)
      frame();
    const auto path = (directory / (std::string(name) + ".pfm")).string();
    environment("REMIX_PATH_LINEAR_CAPTURE", path.c_str());
    frame();
    environment("REMIX_PATH_LINEAR_CAPTURE", "");
    frame();
    frame();
    std::ifstream file(path, std::ios::binary);
    std::string magic;
    int w = 0, h = 0;
    float scale = 0;
    file >> magic >> w >> h >> scale;
    file.get();
    require(file.good() && magic == "PF" && w == width && h == height, "Caustics capture header");
    Image pixels(size_t(w) * h);
    file.read(reinterpret_cast<char *>(pixels.data()), std::streamsize(pixels.size() * sizeof(pixels[0])));
    require(file.good(), "Caustics capture pixels");
    return pixels;
  };
  // The mean over a rectangle of the view, in the floor's units.
  auto mean = [](const Image &image, float x0, float x1, float y0, float y1, int channel = 1) {
    double sum = 0;
    int count = 0;
    for (int y = 0; y < height; ++y)
      for (int x = 0; x < width; ++x) {
        const float u = (float(x) + .5f) / width * 2 - 1, v = (float(y) + .5f) / height * 2 - 1;
        if (u >= x0 && u < x1 && v >= y0 && v < y1)
          sum += image[size_t(y) * width + x][size_t(channel)], ++count;
      }
    return float(sum / std::max(count, 1));
  };
  constexpr float floorDepth = .2f, ballDepth = -.41f;

  // REMIX_TEST_CAUSTICS_ONLY: glass, metal, domes, many, water or lamps, without the rest.
  const char *only = std::getenv("REMIX_TEST_CAUSTICS_ONLY");
  const auto part = [&](const char *name) { return !only || !*only || !std::strcmp(only, name); };

  // The passes compile in the background: wait until the ball's light shows.
  scene = {{floor, 0, floorDepth, false}};
  const auto bare = capture("bare", 60);
  const float lit = mean(bare, -.9f, .9f, -.9f, .9f);
  std::printf("bare floor %.4f\n", lit);
  require(lit > .01f, "The floor is not lit");
  scene.push_back({solidBall, 0, ballDepth, true});
  Image image;
  float centre = 0;
  for (int tries = 0; tries < 200 && centre < 1.5f; ++tries) {
    image = capture("ball", 80);
    centre = mean(image, -.04f, .04f, -.04f, .04f) / lit;
  }
  const float ring = mean(image, .27f, .33f, -.05f, .05f) / lit, outside = mean(image, .6f, .9f, -.5f, .5f) / lit;
  std::printf("ball: centre %.3f, ring %.3f, outside %.3f\n", centre, ring, outside);
  remixapi_GpuPassTimingsEXT timings{};
  timings.structSize = sizeof(timings);
  ok(remixapi_GetGpuPassTimingsEXT(&timings));
  for (uint32_t i = 0; timings.available && i < timings.passCount; ++i)
    if (std::strstr(timings.passes[i].name, "Caustics"))
      std::printf("%s: %.3f ms\n", timings.passes[i].name, timings.passes[i].milliseconds);
  require(centre > 1.5f, "The ball does not focus the sun");
  require(ring < .35f, "The ball casts no shadow around its focus");
  require(std::abs(outside - 1) < .03f, "The floor beside the ball changed");

  if (part("glass")) {
    // Close behind the ball its light is still wide enough for the pixels to
    // sum: all that falls on it but the reflections at its two surfaces (83%).
    scene.front() = {nearFloor, 0, .02f, false};
    image = capture("near", 80);
    const float through = mean(image, -.7f, .7f, -.7f, .7f) / lit, disc = pi * radius * radius / (1.4f * 1.4f);
    const float passed = (through - (1 - disc)) / disc;
    std::printf("near: passed %.3f\n", passed);
    require(passed > .71f && passed < .95f, "The ball loses or makes light");
    scene.front() = {floor, 0, floorDepth, false};

    scene.back().x = .5f;
    image = capture("moved", 0); // the very first frame
    const float left = mean(image, -.04f, .04f, -.04f, .04f) / lit, moved = mean(image, .46f, .54f, -.04f, .04f) / lit;
    std::printf("moved: old place %.3f, new place %.3f\n", left, moved);
    require(moved > 1.5f && std::abs(left - 1) < .05f, "The focus did not follow the ball");

    // A moving body's light has no time to average: its rays must not show as
    // waves. The mean difference from the light at rest, over the bare floor's.
    scene.front() = {farFloor, 0, .5f, false};
    // Nor may the colours of a dispersive one part into specks: the same of how
    // far red and blue are apart.
    for (int variant = 0; variant < 4; ++variant) {
      const auto moving = variant & 1 ? coarseBall : solidBall;
      const bool dispersive = variant >= 2;
      const std::string name = std::string(dispersive ? "dispersive-" : "") + (variant & 1 ? "coarse" : "smooth");
      trace("causticsDispersion", dispersive ? "1" : "0");
      scene.back() = {moving, 0, ballDepth, true};
      const auto still = capture((name + "-still").c_str(), 100);
      for (int i = 40; i > 0; --i) {
        scene.back().x = .01f * float(i);
        frame();
      }
      scene.back().x = 0;
      image = capture((name + "-moving").c_str(), 0);
      double difference = 0, tint = 0;
      int count = 0;
      for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
          const float u = (float(x) + .5f) / width * 2 - 1, v = (float(y) + .5f) / height * 2 - 1;
          if (u * u + v * v < .36f * .36f && u * u + v * v > .1f * .1f) {
            const auto &a = image[size_t(y) * width + x], &b = still[size_t(y) * width + x];
            difference += std::abs(a[1] - b[1]) / lit;
            tint += std::abs((a[0] - a[2]) - (b[0] - b[2])) / lit;
            ++count;
          }
        }
      difference /= count;
      tint /= count;
      std::printf("%s ball moving: %.4f from its light at rest, %.4f in colour\n", name.c_str(), difference, tint);
      require(difference < .03, "The rays of a moving body show");
      require(tint < .04, "The colours of a moving body's rays show");
    }
    trace("causticsDispersion", "0");
    scene.front() = {floor, 0, floorDepth, false};

    scene.back() = {thinBall, 0, ballDepth, true};
    image = capture("thin", 80);
    const float thin = mean(image, -.04f, .04f, -.04f, .04f) / lit;
    std::printf("thin-walled material: centre %.3f\n", thin);
    require(thin > 1.5f, "A closed ball of a thin-walled glass does not focus the sun");

    // A patch takes the light: none of it reaches the floor in its shadow.
    sun = slanted;
    scene = {{floor, 0, .8f, false}, {patch, 0, floorDepth, false}, {solidBall, -.76f, ballDepth, true}};
    image = capture("patch", 80);
    const float on = mean(image, -.36f, -.24f, -.05f, .05f) / lit, under = mean(image, .15f, .4f, -.2f, .2f) / lit;
    std::printf("patch: on it %.3f, on the floor in its shadow %.3f\n", on, under);
    require(on > 1.f && under < .02f, "The ball's light passes an opaque surface");

    // Dispersion: blue bends more than red, and neither gains or loses light.
    sun = above;
    trace("causticsDispersion", "1");
    scene = {{nearFloor, 0, .02f, false}, {solidBall, 0, ballDepth, true}};
    image = capture("dispersion", 100);
    float core[3], all[3];
    for (int c = 0; c < 3; ++c) {
      core[c] = mean(image, -.05f, .05f, -.05f, .05f, c) / lit;
      all[c] = mean(image, -.7f, .7f, -.7f, .7f, c) / lit;
    }
    std::printf("dispersion: core %.2f %.2f %.2f, all %.3f %.3f %.3f\n", core[0], core[1], core[2], all[0], all[1],
                all[2]);
    require(core[2] > core[0] * 1.1f, "Dispersion does not part the colours");
    require(std::abs(all[2] / all[0] - 1) < .04f && std::abs(all[1] / through - 1) < .04f,
            "Dispersion makes or loses light");
    trace("causticsDispersion", "0");

    // A prism throws its colours far past what is behind it, as one spectrum:
    // each runs into the next (yellow between red and green, cyan between green
    // and blue), and red has some of the violet end.
    trace("causticsDispersion", "1");
    scene = {{floor, 0, .8f, false}, {glassPrism, -1.3f, -.6f, true}};
    image = capture("prism", 150);
    std::array<std::array<float, 3>, width> row{};
    float peak[3] = {};
    int top[3] = {};
    for (int x = 0; x < width; ++x)
      for (int c = 0; c < 3; ++c) {
        const float u = float(x) / width * 2 - 1;
        row[size_t(x)][size_t(c)] = mean(image, u, u + 2.f / width, -.1f, .1f, c) / lit - 1;
        if (row[size_t(x)][size_t(c)] > peak[c])
          peak[c] = row[size_t(x)][size_t(c)], top[c] = x;
      }
    for (int x = 0; x < width; x += 8)
      std::printf("%4d %6.2f %6.2f %6.2f\n", x, row[size_t(x)][0], row[size_t(x)][1], row[size_t(x)][2]);
    std::printf("prism: peaks %.2f %.2f %.2f at %d %d %d\n", peak[0], peak[1], peak[2], top[0], top[1], top[2]);
    require(std::min({peak[0], peak[1], peak[2]}) > .15f, "The prism's light does not reach the floor beside it");
    require(top[0] + 6 < top[1] && top[1] + 6 < top[2], "The prism does not part the colours in order");
    auto between = [&](int a, int b) { // the least of the brighter of two colours from one's peak to the other's
      float least = 1;
      for (int x = top[a]; x <= top[b]; ++x)
        least = std::min(least, std::max(row[size_t(x)][size_t(a)] / peak[a], row[size_t(x)][size_t(b)] / peak[b]));
      return least;
    };
    require(between(0, 1) > .35f && between(1, 2) > .35f, "The spectrum has gaps between its colours");
    float palest = 0; // the least of the three colours to the most, where there is light
    for (const auto &colour : row) {
      const float most = std::max({colour[0], colour[1], colour[2]});
      if (most > .25f)
        palest = std::max(palest, std::min({colour[0], colour[1], colour[2]}) / most);
    }
    std::printf("prism: palest %.2f\n", palest);
    require(palest < .45f, "The spectrum is three colours over one another, pale where they meet");
    trace("causticsDispersion", "0");
  }

  if (part("metal")) {
    // A metal plate on edge, the sun falling on it from the side: the floor has
    // the sun twice where its reflection lands, 0.75 along x for each along z.
    sun = leaning;
    scene = {{floor, 0, floorDepth, false}};
    const auto bareLeaning = capture("leaning-bare", 60);
    auto reflected = [&](float x0, float x1, float y) {
      return mean(image, x0, x1, -y, y) / mean(bareLeaning, x0, x1, -y, y);
    };
    scene.push_back({mirror, -1.3f, -.5f, true});
    image = capture("mirror", 120);
    const float spot = -1.29f + .75f * (floorDepth + .5f), patchLight = reflected(spot - .06f, spot + .06f, .1f),
                beside = reflected(spot + .25f, .9f, .5f);
    std::printf("mirror: patch %.3f, beside it %.3f\n", patchLight, beside);
    require(patchLight > 1.8f && patchLight < 2.1f, "The mirror's patch of sun is not as bright as the sun");
    require(std::abs(beside - 1) < .04f, "The floor beside the mirror's patch changed");
    scene.back().mesh = roughPlate;
    image = capture("mirror-rough", 120);
    const float dull = reflected(spot - .06f, spot + .06f, .1f);
    std::printf("rough metal: patch %.3f\n", dull);
    require(dull < 1.1f, "Rough metal throws a sharp patch");
    scene.back().mesh = mirror;
    trace("causticsMirrors", "0");
    image = capture("mirror-off", 120);
    const float noPatch = reflected(spot - .06f, spot + .06f, .1f);
    std::printf("reflected sunlight off: patch %.3f\n", noPatch);
    require(noPatch < 1.05f, "Metal reflects the sun while that is off");
    trace("causticsMirrors", "1");

    // Where a metal ball sends the sun is known: a ray that meets it at an angle
    // t from its top leaves at 2t. So thin a light must not show the rays it is
    // made of, at rest or while the ball moves.
    auto ballLight = [&](float across) { // on the floor 1.4 below, over the sun's own
      const auto lands = [&](float t) {
        return radius * std::sin(t) + (1.4f + radius * std::cos(t)) * std::tan(pi - 2 * t);
      };
      float low = pi / 4 + .02f, high = pi / 2;
      for (int i = 0; i < 40; ++i)
        (lands(.5f * (low + high)) > across ? low : high) = .5f * (low + high);
      const float slope = (lands(low + .001f) - lands(low - .001f)) / .002f;
      return radius * radius * std::sin(low) * std::cos(low) / (across * std::abs(slope));
    };
    sun = above;
    scene = {{floor, 0, .8f, false}, {metalBall, 0, -.6f, true}};
    for (int variant = 0; variant < 2; ++variant) {
      if (variant)
        for (int i = 40; i > 0; --i) {
          scene.back().x = .01f * float(i);
          frame();
        }
      scene.back().x = 0;
      image = capture(variant ? "metal-ball-moving" : "metal-ball", variant ? 0 : 200);
      double off = 0, sum = 0, expected = 0;
      int count = 0;
      for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
          const float u = (float(x) + .5f) / width * 2 - 1, v = (float(y) + .5f) / height * 2 - 1;
          const float across = std::hypot(u, v);
          if (across < .55f) // (its corners are at 1.4)
            continue;
          const float light = ballLight(across);
          const float got = image[size_t(y) * width + x][1] / lit - 1;
          sum += got;
          expected += light;
          off += (got - light) * (got - light);
          ++count;
        }
      const double noise = std::sqrt(off / count) / (expected / count), share = sum / expected;
      std::printf("metal ball%s: %.3f of the light it reflects, %.3f off it a pixel\n", variant ? " moving" : "", share,
                  noise);
      check(std::abs(share - 1) < .15, "A metal ball's reflected light is not what it should be");
      check(noise < .35, "The rays of the light a metal ball reflects show");
    }
  }

  if (part("domes")) {
    // Hollow glass domes, open below: one with a wall whose rim is open, as a
    // model's whose edge another part covers, and one of a single sheet, drawn
    // from both sides. Neither is a lens: the sun goes through nearly as it was,
    // less towards the rim, and some of it off the far side's inside.
    sun = slanted;
    scene = {{floor, 0, .02f, false}};
    const auto bareSlanted = capture("slanted-bare", 60);
    for (int variant = 0; variant < 3; ++variant) {
      const char *names[] = {"dome-wall", "dome-twin", "dome-sheet"};
      scene = {{floor, 0, .02f, false}, {variant == 0 ? wallDome : variant == 1 ? twinDome : sheetDome, 0, 0, true}};
      image = capture(names[variant], 200);
      trace("causticsMirrors", "0");
      const auto plain = capture((std::string(names[variant]) + "-plain").c_str(), 200);
      trace("causticsMirrors", "1");
      const auto share = [&](const Image &of, float x0, float x1, float y) {
        return mean(of, x0, x1, -y, y) / mean(bareSlanted, x0, x1, -y, y);
      };
      const float through = share(plain, -.1f, .1f, .1f),
                  rim = std::min(share(plain, .42f, .46f, .05f), share(plain, .46f, .5f, .05f)),
                  off = share(image, .3f, .4f, .1f) - share(plain, .3f, .4f, .1f);
      std::printf("%s: through %.3f, by the rim %.3f, off its inside %.3f\n", names[variant], through, rim, off);
      check(through > .75f && through < 1.02f, "A hollow dome bends the sun as a solid one");
      check(rim < through - .1f, "A hollow dome casts no shade by its rim");
      check(off > .02f, "A hollow dome reflects no sun inside");
    }
  }

  // Bodies do not compete: forty balls that move all have their focus and
  // their shade, in every frame.
  if (part("many")) {
    sun = above;
    const auto place = [&](float shift) {
      scene = {{floor, 0, .16f, false}};
      for (int i = 0; i < 40; ++i)
        scene.push_back(
            {solidBall, -.86f + .19f * float(i % 10) + shift, .05f, true, -.75f + .5f * float(i / 10), .15f});
    };
    place(0);
    for (int i = 0; i < 60; ++i)
      frame();
    float dimmest = 1e30f, lightest = 0;
    for (int step = 0; step < 4; ++step) {
      place(.02f * float(step));
      image = capture(("many-" + std::to_string(step)).c_str(), 0);
      for (size_t i = 1; i < scene.size(); ++i) {
        const float x = scene[i].x, y = scene[i].y;
        dimmest = std::min(dimmest, mean(image, x - .012f, x + .012f, y - .016f, y + .016f) / lit);
        if (step == 0) // (the sun's shadow filter follows a moving shadow over a few frames)
          lightest = std::max(lightest, mean(image, x + .038f, x + .05f, y - .01f, y + .01f) / lit);
      }
    }
    std::printf("forty moving balls: dimmest focus %.3f, lightest shade %.3f\n", dimmest, lightest);
    check(dimmest > 1.3f, "A ball among many has no focus");
    check(lightest < .8f, "A ball among many casts no shade");
  }

  // Water over the floor, a single face of a clear body: all the light goes
  // through but what its surface reflects, evenly, and in from the first frame on.
  if (part("water")) {
    sun = slanted;
    scene = {{floor, 0, .5f, false}};
    const auto dry = capture("dry", 60);
    scene.push_back({waterFace, 0, .1f, true});
    for (int i = 0; i < 60; ++i)
      frame();
    image = capture("water", 0);
    const float all = mean(image, -.8f, .8f, -.8f, .8f) / mean(dry, -.8f, .8f, -.8f, .8f);
    double off = 0;
    int count = 0;
    for (int y = 16; y < height - 16; ++y)
      for (int x = 32; x < width - 32; ++x, ++count)
        off += std::abs(image[size_t(y) * width + x][1] / dry[size_t(y) * width + x][1] - all);
    std::printf("water: passed %.3f, uneven by %.3f\n", all, off / count);
    check(all > .9f && all < 1.02f, "Water loses or makes light");
    check(off / count < .08, "The rays through still water show");

    // A pane in it, as an aquarium's, passes the light on to what is behind it: it
    // once held it in as the water's own surface would.
    scene.push_back({tankPane, 0, .1f, true});
    const auto paned = capture("water-pane", 60);
    const float behind = mean(paned, .03f, .13f, -.7f, .7f) / mean(image, .03f, .13f, -.7f, .7f);
    std::printf("water: %.3f of the light passes a pane in it\n", behind);
    check(behind > .75f && behind < 1.1f, "A pane in water holds the light back");
    scene.pop_back();

    // Seen aslant, the water shifts what is under it: the light still shows on
    // the floor it lands on.
    camera.view[2][0] = -.75f;
    camera.view[3][0] = .375f;
    scene.pop_back();
    const auto dryAslant = capture("dry-aslant", 60);
    scene.push_back({waterFace, 0, .1f, true});
    image = capture("water-aslant", 60);
    const float aslant = mean(image, -.6f, .6f, -.6f, .6f) / mean(dryAslant, -.6f, .6f, -.6f, .6f);
    std::printf("water seen aslant: passed %.3f\n", aslant);
    check(aslant > .8f && aslant < 1.05f, "The light under water does not show from aslant");
    camera.view[2][0] = camera.view[3][0] = 0;

    // The sun moves a little each frame, as with a day's clock: the light of a ball stays as bright.
    std::vector<float> levels;
    scene = {{floor, 0, floorDepth, false}, {solidBall, 0, ballDepth, true}};
    for (int i = 0; i < 24; ++i) {
      sun = drifting[size_t(i)];
      if (i < 4)
        frame();
      else
        image = capture("drift", 0), levels.push_back(mean(image, -.5f, .5f, -.5f, .5f) / lit);
    }
    const auto [low, high] = std::minmax_element(levels.begin(), levels.end());
    std::printf("moving sun: light around the ball %.3f to %.3f\n", *low, *high);
    check(*high / *low < 1.06f, "The light flickers while the sun moves");
    sun = above;
  }

  if (part("lamps")) {
    // A lamp above the floor, no sun. (The frames kept fresh leave the denoiser of
    // lamps' light no history, and it nearly nothing of them.)
    trace("localDenoiser", "0");
    sun = lamp;
    scene = {{floor, 0, floorDepth, false}};
    const auto dark = capture("lamp-bare", 60);
    // A flat mirror beside it throws the light of the lamp's image behind it.
    scene.push_back({mirror, -.3f, -.5f, true});
    image = capture("lamp-mirror", 150);
    double got = 0, due = 0;
    for (int y = 0; y < height; ++y)
      for (int x = 0; x < width; ++x) {
        const float u = (float(x) + .5f) / width * 2 - 1, v = (float(y) + .5f) / height * 2 - 1;
        if (u < -.14f || u > -.05f || std::abs(v) > .15f)
          continue;
        const size_t at = size_t(y) * width + size_t(x);
        const float from = u * u + v * v + 3.24f, image2 = (u + .58f) * (u + .58f) + v * v + 3.24f;
        got += image[at][1] - dark[at][1];
        due += dark[at][1] * std::pow(from / image2, 1.5f);
      }
    std::printf("lamp: %.3f of the light its image in a mirror sheds\n", got / due);
    check(std::abs(got / due - 1) < .06, "A lamp's reflected light is not as bright as the lamp");
    // Through a ball: gathered, and none of it lost or made.
    const auto through = [&](const Image &with, const Image &without) {
      return mean(with, -.95f, .95f, -.95f, .95f) / mean(without, -.95f, .95f, -.95f, .95f);
    };
    const auto at = [&](const Image &with, const Image &without, float x) {
      return mean(with, x - .04f, x + .04f, -.04f, .04f) / mean(without, x - .04f, x + .04f, -.04f, .04f);
    };
    scene = {{floor, 0, floorDepth, false}, {solidBall, 0, ballDepth, true}};
    const auto ballLit = capture("lamp-ball", 150);
    std::printf("lamp through a ball: centre %.3f, in its shadow %.3f, in all %.3f\n", at(ballLit, dark, 0),
                at(ballLit, dark, .5f), through(ballLit, dark));
    check(at(ballLit, dark, 0) > 3 && at(ballLit, dark, .5f) < .35f, "A ball does not gather a lamp's light");
    check(through(ballLit, dark) > .85f && through(ballLit, dark) < 1.02f, "A ball loses or makes a lamp's light");
    // With the sun: as much as both alone.
    also = above;
    const auto both = capture("lamp-and-sun", 150);
    also = nullptr;
    sun = above;
    const auto sunLit = capture("lamp-sun-alone", 150);
    double apart = 0, all = 0;
    for (size_t i = 0; i < both.size(); ++i)
      apart += std::abs(both[i][1] - sunLit[i][1] - ballLit[i][1]), all += both[i][1];
    std::printf("lamp and sun: %.3f off both alone\n", apart / all);
    check(apart / all < .04, "The lamp's and the sun's light do not add up");
    // A spot light whose cone the ball holds.
    sun = spot;
    scene.pop_back();
    const auto spotBare = capture("spot-bare", 60);
    scene.push_back({solidBall, 0, ballDepth, true});
    image = capture("spot-ball", 150);
    std::printf("spot through a ball: in all %.3f\n", through(image, spotBare));
    check(through(image, spotBare) > .85f && through(image, spotBare) < 1.02f,
          "A ball loses or makes a spot light's light");
    // Off: it passes the glass as any sheet.
    sun = lamp;
    trace("causticsLocalLights", "0");
    image = capture("lamp-off", 150);
    std::printf("lamps off: centre %.3f\n", at(image, dark, 0));
    check(at(image, dark, 0) < 1.05f, "A lamp's light is traced while that is off");
    trace("causticsLocalLights", "1");
    trace("localDenoiser", "1");
  }

  sun = above;
  trace("caustics", "0");
  scene = {{floor, 0, floorDepth, false}, {solidBall, 0, ballDepth, true}};
  image = capture("off", 80);
  const float off = mean(image, -.04f, .04f, -.04f, .04f) / lit;
  std::printf("caustics off: centre %.3f\n", off);
  require(off < 1.02f, "Caustics are drawn while off");
  ok(api.Shutdown());
  require(!failed, "Glass caustics failed");
  std::puts("Glass caustics passed");
  return 0;
}
