// A light shaft whose ends are cut by planes (remixapi_VolumeShaftEndsEXT),
// seen side-on: from a window in the wall x = 0 slanting down to the floor
// z = -5.75, it glows within that outline and nowhere else. Without the planes
// it ends square to its axis, past the wall and below the floor.
#include "runtime/prepared.h"
#include <remix/remix_native_ext.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include <image/stb_image.h>

namespace {
  void require(bool value, const char *message) {
    if (!value) {
      std::fprintf(stderr, "FAIL: %s\n", message);
      std::exit(1);
    }
  }
  void check(remixapi_ErrorCode code, int line) {
    if (code) {
      std::fprintf(stderr, "FAIL: API call failed (code %d, line %d)\n", int(code), line);
      std::exit(1);
    }
  }
#define ok(call) check((call), __LINE__)
} // namespace

int main(int argc, char **argv) {
  require(argc > 1, "Expected a capture directory");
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
  startup.windowWidth = 640;
  startup.windowHeight = 480;
#endif
  ok(api.Startup(&startup));
  remixapi_BackendCapabilitiesEXT caps{};
  caps.structSize = sizeof(caps);
  ok(remixapi_GetBackendCapabilitiesEXT(&caps));
  if (!(caps.supportedBackends & 2)) {
    ok(api.Shutdown());
    return 77;
  }
  auto config = [&](const char *key, const char *value) {
    ok(api.SetConfigVariable((std::string("rtx.native.pathtrace.") + key).c_str(), value));
  };
  ok(remixapi_SetConfigDefaultEXT("rtx.native.hdr", "0"));
  ok(api.SetConfigVariable("rtx.native.vsync", "0"));
  ok(api.SetConfigVariable("rtx.native.asyncPresent", "0"));
  for (const char *key : {"autoExposure", "bloom", "sigma", "sharc"})
    config(key, "0");
  config("upscaler", "off");
  config("bounces", "0");
  ok(api.SetConfigVariable("rtx.native.backend", "pathtrace"));

  // A black wall behind it all.
  remixapi_MaterialInfoOpaqueEXT opaque{};
  opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
  opaque.opacityConstant = opaque.roughnessConstant = 1;
  opaque.alphaTestType = 7;
  remixapi_MaterialInfo material{};
  material.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
  material.pNext = &opaque;
  material.hash = 0x500;
  remixapi_MaterialHandle black{};
  ok(api.CreateMaterial(&material, &black));
  remixapi_HardcodedVertex vertices[4]{};
  for (unsigned i = 0; i < 4; ++i) {
    vertices[i].position[0] = i == 0 || i == 3 ? -200.f : 200.f;
    vertices[i].position[1] = 60;
    vertices[i].position[2] = i < 2 ? -200.f : 200.f;
    vertices[i].normal[1] = -1;
    vertices[i].color = 0xffffffff;
  }
  const uint32_t indices[] = {0, 1, 2, 0, 2, 3};
  remixapi_MeshInfoSurfaceTriangles surface{};
  surface.vertices_values = vertices;
  surface.vertices_count = 4;
  surface.indices_values = indices;
  surface.indices_count = 6;
  surface.material = black;
  remixapi_MeshInfo mesh{};
  mesh.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
  mesh.hash = 0x501;
  mesh.surfaces_values = &surface;
  mesh.surfaces_count = 1;
  remixapi_MeshHandle wall{};
  ok(api.CreateMeshBatched(&mesh, &wall));

  // The outline (x, z): the window's bottom and top, the floor's far and near edge.
  const float outline[4][2] = {{0, 0}, {0, 12.5f}, {17.5f, -5.75f}, {5.25f, -5.75f}};
  // Signed distance past the sides: negative inside.
  auto outside = [&](float x, float z) {
    float most = -1e9f;
    for (int i = 0; i < 4; ++i) {
      const float *a = outline[i], *b = outline[(i + 1) % 4];
      const float ex = b[0] - a[0], ez = b[1] - a[1];
      most = std::max(most, ((x - a[0]) * -ez + (z - a[1]) * ex) / std::hypot(ex, ez)); // (clockwise)
    }
    return most;
  };
  // The tapered box with those sides: halfway between them, its caps past the corners.
  const float lower = std::atan2(-5.75f, 5.25f), upper = std::atan2(-18.25f, 17.5f), angle = (lower + upper) / 2;
  const float a[2] = {std::cos(angle), std::sin(angle)}, across[2] = {-a[1], a[0]};
  auto side = [&](const float *corner, float slope, float at) { // a side's place across, `at` along the axis
    const float t = (at - (corner[0] * a[0] + corner[1] * a[1])) / std::cos(slope - angle);
    const float x = corner[0] + t * std::cos(slope), z = corner[1] + t * std::sin(slope);
    return x * across[0] + z * across[1];
  };
  const float start = 12.5f * a[1], end = 17.5f * a[0] - 5.75f * a[1];
  const float low0 = side(outline[0], lower, start), high0 = side(outline[1], upper, start);
  const float low1 = side(outline[0], lower, end), high1 = side(outline[1], upper, end);
  const float middle = (low0 + high0) / 2, half0 = (high0 - low0) / 2, half1 = (high1 - low1) / 2;
  remixapi_VolumeShaftEndsEXT ends{};
  ends.sType = REMIXAPI_STRUCT_TYPE_VOLUME_SHAFT_ENDS_EXT;
  ends.nearNormal = {1, 0, 0};
  ends.farPoint = {11, 0, -5.75f};
  ends.farNormal = {0, 0, 1};
  remixapi_VolumeShaftEXT shaft{};
  shaft.sType = REMIXAPI_STRUCT_TYPE_VOLUME_SHAFT_EXT;
  shaft.origin = {a[0] * start + across[0] * middle, 0, a[1] * start + across[1] * middle};
  shaft.axis = {a[0] * (end - start), 0, a[1] * (end - start)};
  shaft.halfU = {across[0] * half0, 0, across[1] * half0};
  shaft.halfV = {0, 4, 0};
  shaft.farScaleU = half1 / half0;
  shaft.farScaleV = 1;
  shaft.radiance = {.1f, .1f, .1f};
  shaft.farFade = 1;
  shaft.shape = REMIXAPI_VOLUME_SHAFT_BOX_EXT;

  constexpr float eye[3] = {8, -100, 3}, fov = 20;
  auto frame = remix::test::preparedFrame([&] {
    ok(api.PumpEvents());
    remixapi_CameraInfoParameterizedEXT view{};
    view.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO_PARAMETERIZED_EXT;
    view.position = {eye[0], eye[1], eye[2]};
    view.forward = {0, 1, 0};
    view.up = {0, 0, 1};
    view.right = {1, 0, 0};
    view.aspect = 4.f / 3;
    view.fovYInDegrees = fov;
    view.nearPlane = .05f;
    view.farPlane = 1000;
    remixapi_CameraInfo camera{};
    camera.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO;
    camera.pNext = &view;
    ok(api.SetupCamera(&camera));
    remixapi_InstanceInfo instance{};
    instance.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
    instance.mesh = wall;
    instance.doubleSided = 1;
    for (int i = 0; i < 3; ++i)
      instance.transform.matrix[i][i] = 1;
    ok(api.DrawInstance(&instance));
    ok(remixapi_DrawVolumeShaftsEXT(&shaft, 1));
    ok(api.Present(nullptr));
  });
  // How many of the places looked at are lit, or dark, against the outline.
  struct Result {
    int wrongLit = 0, wrongDark = 0, lit = 0, dark = 0;
  };
  auto look = [&](const std::string &name) {
    for (int i = 0; i < 60; ++i)
      frame();
    const auto path = (directory / (name + ".png")).string();
    std::filesystem::remove(path);
    ok(api.RequestPresentedScreenshot(path.c_str()));
    int width = 0, height = 0, channels = 0;
    stbi_uc *pixels = nullptr; // null until the file is written
    for (int i = 0; i < 1000 && !pixels; ++i) {
      frame();
      if (!(pixels = stbi_load(path.c_str(), &width, &height, &channels, 4)))
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    require(pixels && width > 64 && height > 64, "Missing captured image");
    Result result;
    const float reach = std::tan(fov * 3.14159265f / 360);
    for (int y = 4; y < height; y += 4)
      for (int x = 4; x < width; x += 4) {
        // Where the pixel's ray passes through the shaft's middle and its faces.
        const float dx = (2 * (x + .5f) / width - 1) * reach * 4 / 3, dz = (1 - 2 * (y + .5f) / height) * reach;
        const float before = outside(eye[0] + dx * 96, eye[2] + dz * 96);
        const float behind = outside(eye[0] + dx * 104, eye[2] + dz * 104);
        const bool lit = pixels[(size_t(y) * width + x) * 4] > 24;
        if (before < -.2f && behind < -.2f) {
          ++result.lit;
          result.wrongDark += !lit;
        } else if (before > .2f && behind > .2f) {
          ++result.dark;
          result.wrongLit += lit;
        }
      }
    stbi_image_free(pixels);
    std::printf("%s: %d of %d inside dark, %d of %d outside lit\n", name.c_str(), result.wrongDark, result.lit,
                result.wrongLit, result.dark);
    std::fflush(stdout);
    return result;
  };
  for (const uint32_t flags : {0u, REMIXAPI_VOLUME_SHAFT_SHADOWED_EXT}) {
    shaft.flags = flags;
    const std::string kind = flags ? "shadowed-" : "";
    shaft.pNext = nullptr;
    const auto square = look(kind + "square");
    require(square.wrongDark == 0 && square.wrongLit > square.lit / 8, "Ending at its caps it reaches past its ends");
    shaft.pNext = &ends;
    const auto cut = look(kind + "cut");
    require(cut.lit > 500 && cut.wrongDark == 0 && cut.wrongLit == 0, "Cut by its ends' planes it fills the outline");
  }
  ok(api.Shutdown());
  std::printf("shaft ends test passed\n");
  return 0;
}
