// SCCR height-map displacement on the GPU (docs/features/sccr-displacement.md):
// a displaced quad and a displaced sphere ("boulder"), checked through the
// displacement debug views and the albedo view, with rasterized and traced
// primaries. Written alongside the CPU tests (relief_march.cpp,
// relief_shell_march.cpp); it needs a GPU with the path tracer.
//   - Off: the views show "displacement off" (dark red) and the albedo is flat.
//   - Layer 1: the quad's pixels carry a record (cone ratio view not black),
//     the cone error stays small, the depth scale view is not "unknown", and
//     the albedo moves against the flat image.
//   - Layer 2 (raster primaries only): the sphere's shell march meets the
//     relief at the centre (shell result view green) once its shell data is
//     built.
#include "runtime/prepared.h"
#include <SDL3/SDL.h>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <remix/remix_native_ext.h>
#include <string>
#include <vector>
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include <image/stb_image.h>

namespace {
  void require(bool value, const char *message) {
    if (!value) {
      std::fprintf(stderr, "%s\n", message);
      std::exit(1);
    }
  }
  void ok(remixapi_ErrorCode code) { require(!code, "Displacement API failure"); }
  using Color = std::array<float, 3>;
  using Image = std::vector<Color>;
  bool near(Color a, Color b, float tolerance) {
    for (unsigned c = 0; c < 3; ++c)
      if (std::abs(a[c] - b[c]) >= tolerance)
        return false;
    return true;
  }
} // namespace

int main(int argc, char **argv) {
  require(argc == 2, "Supply screenshot directory");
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
  startup.windowWidth = startup.windowHeight = 128;
#endif
  ok(api.Startup(&startup));
  ok(api.SetConfigVariable("rtx.native.pathtrace.autoExposure", "0"));
  ok(api.SetConfigVariable("rtx.native.pathtrace.bloom", "0"));
  ok(api.SetConfigVariable("rtx.native.pathtrace.upscaler", "off"));
  remixapi_BackendCapabilitiesEXT caps{};
  caps.structSize = sizeof(caps);
  ok(remixapi_GetBackendCapabilitiesEXT(&caps));
  if (!(caps.supportedBackends & 2)) {
    ok(api.Shutdown());
    return 77;
  }
  // The pipelines are made with displacement off: turned on later, all must follow.
  ok(api.SetConfigVariable("rtx.displacement.mode", "0"));
  ok(api.SetConfigVariable("rtx.native.backend", "pathtrace"));
  ok(api.SetConfigVariable("rtx.native.vsync", "0"));
  auto config = [&](const char *key, const char *value) { ok(api.SetConfigVariable(key, value)); };
  config("rtx.native.pathtrace.bounces", "1");
  config("rtx.native.pathtrace.samples", "1");
  // No disk cache: the fixture must not depend on earlier runs.
  config("rtx.displacement.coneMap.enableDiskCache", "0");

  // A 64 x 64 height map of raised 8 x 8 blocks (64 x 64 or less: full cones
  // at once), and an albedo of the same pattern in other colours.
  constexpr uint32_t size = 64;
  std::vector<uint8_t> heights(size * size * 4), albedo(size * size * 4);
  for (uint32_t y = 0; y < size; ++y)
    for (uint32_t x = 0; x < size; ++x) {
      const bool raised = ((x / 8) + (y / 8)) % 2 == 0;
      uint8_t *h = &heights[(y * size + x) * 4], *a = &albedo[(y * size + x) * 4];
      h[0] = h[1] = h[2] = raised ? 255 : 0;
      h[3] = 255;
      a[0] = raised ? 230 : 30;
      a[1] = raised ? 200 : 60;
      a[2] = raised ? 40 : 200;
      a[3] = 255;
    }
  auto texture = [&](uint64_t hash, const std::vector<uint8_t> &pixels, remixapi_Format format) {
    remixapi_TextureInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_INFO;
    info.hash = hash;
    info.width = info.height = size;
    info.depth = info.mipLevels = 1;
    info.format = format;
    info.data = pixels.data();
    info.dataSize = pixels.size();
    remixapi_TextureHandle handle{};
    ok(api.CreateTexture(&info, &handle));
  };
  texture(0xe1, heights, REMIXAPI_FORMAT_R8G8B8A8_UNORM);
  texture(0xe2, albedo, REMIXAPI_FORMAT_R8G8B8A8_SRGB);
  const auto heightName = std::filesystem::path("0xe1"), albedoName = std::filesystem::path("0xe2");

  remixapi_MaterialInfoOpaqueEXT opaque{};
  opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
  opaque.albedoConstant = {1, 1, 1};
  opaque.opacityConstant = 1;
  opaque.alphaTestType = 7;
  opaque.roughnessConstant = .8f;
  opaque.heightTexture = heightName.c_str();
  opaque.displaceIn = .08f;
  remixapi_MaterialInfo mat{};
  mat.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
  mat.hash = 0x5ccf;
  mat.pNext = &opaque;
  mat.albedoTexture = albedoName.c_str();
  remixapi_MaterialHandle material{};
  ok(api.CreateMaterial(&mat, &material));

  uint64_t next = 1;
  auto mesh = [&](std::vector<remixapi_HardcodedVertex> v, std::vector<uint32_t> indices) {
    remixapi_MeshInfoSurfaceTriangles surface{};
    surface.vertices_values = v.data();
    surface.vertices_count = v.size();
    surface.indices_values = indices.data();
    surface.indices_count = indices.size();
    surface.material = material;
    remixapi_MeshInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
    info.hash = next++;
    info.surfaces_values = &surface;
    info.surfaces_count = 1;
    remixapi_MeshHandle handle{};
    ok(api.CreateMesh(&info, &handle));
    return handle;
  };
  // The quad: 4 x 4 units at z = 3, the texture repeated twice, seen head on.
  std::vector<remixapi_HardcodedVertex> quadVertices(4);
  for (int i = 0; i < 4; ++i) {
    auto &v = quadVertices[i];
    v.position[0] = i == 0 || i == 3 ? -2.f : 2.f;
    v.position[1] = i < 2 ? -2.f : 2.f;
    v.position[2] = 3;
    v.normal[2] = -1;
    v.texcoord[0] = i == 0 || i == 3 ? 0.f : 2.f;
    v.texcoord[1] = i < 2 ? 2.f : 0.f;
    v.color = 0xffffffff;
  }
  const auto quad = mesh(quadVertices, {0, 1, 2, 0, 2, 3});
  // The boulder: a UV sphere of radius 1.5 at z = 4, smooth normals.
  std::vector<remixapi_HardcodedVertex> sphereVertices;
  std::vector<uint32_t> sphereIndices;
  constexpr int rings = 24, segments = 48;
  for (int r = 0; r <= rings; ++r)
    for (int s = 0; s <= segments; ++s) {
      const float theta = 3.14159265f * r / rings, phi = 2 * 3.14159265f * s / segments;
      const float n[3] = {std::sin(theta) * std::cos(phi), std::cos(theta), std::sin(theta) * std::sin(phi)};
      remixapi_HardcodedVertex v{};
      for (int c = 0; c < 3; ++c)
        v.normal[c] = n[c];
      v.position[0] = 1.5f * n[0];
      v.position[1] = 1.5f * n[1];
      v.position[2] = 4 + 1.5f * n[2];
      v.texcoord[0] = 4.f * s / segments;
      v.texcoord[1] = 2.f * r / rings;
      v.color = 0xffffffff;
      sphereVertices.push_back(v);
    }
  for (int r = 0; r < rings; ++r)
    for (int s = 0; s < segments; ++s) {
      const uint32_t a = r * (segments + 1) + s, b = a + segments + 1;
      sphereIndices.insert(sphereIndices.end(), {a, b, a + 1, a + 1, b, b + 1});
    }
  const auto boulder = mesh(sphereVertices, sphereIndices);

  remixapi_CameraInfo camera{};
  camera.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO;
  for (int i = 0; i < 4; ++i)
    camera.view[i][i] = 1;
  camera.projection[0][0] = camera.projection[1][1] = 1.2f;
  camera.projection[2][2] = 100.f / 99.95f;
  camera.projection[2][3] = 1;
  camera.projection[3][2] = -5.f / 99.95f;
  remixapi_LightInfoDistantEXT distant{};
  distant.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DISTANT_EXT;
  distant.direction = {.4f, -.5f, .77f};
  distant.angularDiameterDegrees = .5f;
  remixapi_LightInfo light{};
  light.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO;
  light.pNext = &distant;
  light.hash = 0x5;
  light.radiance = {4, 4, 4};
  remixapi_LightHandle sun{};
  ok(api.CreateLight(&light, &sun));
  remixapi_MeshHandle shown = quad;
  auto frame = remix::test::preparedFrame([&] {
    ok(api.PumpEvents());
    ok(api.SetupCamera(&camera));
    ok(api.DrawLightInstance(sun));
    remixapi_InstanceInfo instance{};
    instance.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
    instance.mesh = shown;
    for (int i = 0; i < 3; ++i)
      instance.transform.matrix[i][i] = 1;
    ok(api.DrawInstance(&instance));
    ok(api.Present(nullptr));
  });
  int width = 0, height = 0;
  auto capture = [&](const std::string &name, unsigned view) {
    config("rtx.native.pathtrace.debugView", std::to_string(view).c_str());
    for (int i = 0; i < 4; ++i)
      frame();
    const auto file = (directory / (name + ".png")).string();
    ok(remix::test::requestScreenshot(api, file.c_str(), frame));
    frame();
    frame();
    int channels;
    auto *data = stbi_load(file.c_str(), &width, &height, &channels, 4);
    require(data, "Missing displacement capture");
    Image image(size_t(width) * height);
    for (size_t i = 0; i < image.size(); ++i)
      for (unsigned c = 0; c < 3; ++c)
        image[i][c] = std::pow(data[i * 4 + c] / 255.f, 2.2f);
    stbi_image_free(data);
    return image;
  };
  auto centre = [&](const Image &image) { return image[(height / 2) * width + width / 2]; };
  // Mean of a centred square of half the image's width.
  auto mean = [&](const Image &image, unsigned channel) {
    double sum = 0;
    int count = 0;
    for (int y = height / 4; y < 3 * height / 4; ++y)
      for (int x = width / 4; x < 3 * width / 4; ++x, ++count)
        sum += image[size_t(y) * width + x][channel];
    return float(sum / count);
  };
  const Color off = {std::pow(.35f, 2.2f), 0, 0}; // the views' "displacement is off"

  // Off: every displacement view says so, and the albedo is the flat image.
  config("rtx.displacement.mode", "0");
  const auto flat = capture("off-albedo", 1);
  require(near(centre(capture("off-cones", 16)), off, .05f), "Cone ratio view not 'off' with displacement off");

  config("rtx.displacement.mode", "SCCR");
  for (const std::string primary : {"raster", "ray"}) {
    config("rtx.native.pathtrace.primaryVisibility", primary.c_str());
    const std::string prefix = "quad-" + primary;
    // The displacement variants compile in the background: the quad is flat
    // (black in the cone ratio view) until they are there.
    const auto started = std::chrono::steady_clock::now();
    for (;;) {
      const auto pixel = centre(capture(prefix + "-waiting", 16));
      if (!near(pixel, off, .05f) && !near(pixel, {0, 0, 0}, .01f))
        break;
      require(std::chrono::steady_clock::now() - started < std::chrono::minutes(4),
              "Displacement turned on in a running tracer never reached the primary surfaces");
    }
    const auto displaced = capture(prefix + "-albedo", 1);
    double moved = 0;
    for (size_t i = 0; i < displaced.size(); ++i)
      moved += near(displaced[i], flat[i], .02f) ? 0 : 1;
    require(moved > .02 * displaced.size(), "Displacement left the albedo flat");
    const auto cones = centre(capture(prefix + "-cones", 16));
    require(!near(cones, off, .05f) && !near(cones, {0, 0, 0}, .01f), "Quad pixel not displaced (cone ratio view)");
    const auto error = capture(prefix + "-error", 17);
    require(mean(error, 0) < .25f && mean(error, 1) > .5f, "Cone error over a quarter of two texels on average");
    require(!near(centre(capture(prefix + "-scale", 18)), {1, 0, 1}, .05f), "Depth scale view reports no density");
    std::printf("Layer 1 verified with %s primaries\n", primary.c_str());
  }

  // Layer 2: the boulder with shell tracing, rasterized primaries.
  config("rtx.native.pathtrace.primaryVisibility", "raster");
  config("rtx.displacement.shell.enable", "1");
  shown = boulder;
  for (int i = 0; i < 16; ++i)
    frame(); // the shell data is built during mesh conversion
  const auto result = centre(capture("boulder-shell-result", 22));
  require(result[1] > .3f && result[0] < .2f && result[2] < .2f, "Shell march did not meet the relief at the centre");
  const auto edges = capture("boulder-shell-edges", 19);
  require(!near(centre(edges), {std::pow(.3f, 2.2f), 0, std::pow(.4f, 2.2f)}, .05f),
          "Shell edges view reports shell tracing off");
  std::printf("Layer 2 verified on the boulder\n");

  ok(api.DestroyMesh(quad));
  ok(api.DestroyMesh(boulder));
  ok(api.DestroyMaterial(material));
  ok(api.DestroyLight(sun));
  ok(api.Shutdown());
  std::puts("SCCR displacement GPU fixture: all checks passed");
  return 0;
}
