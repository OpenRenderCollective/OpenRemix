// Two blended panes in front of a wall, seen through a pair of ray portals: the
// layers behind the first are met along the line it is seen on, so the view is
// the one a camera past the portals has. The second pane was looked for from
// the camera on the near side, and what lay there showed in its place.
#include "runtime/prepared.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <remix/remix_native_ext.h>
#include <string>
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include <image/stb_image.h>
#include "runtime/window_size.h"

namespace {
  void require(bool value, const char *message) {
    if (!value) {
      std::fprintf(stderr, "%s\n", message);
      std::exit(1);
    }
  }
  void ok(remixapi_ErrorCode result) { require(!result, "Portal glass API failure"); }
} // namespace

int main(int argc, char **argv) {
  require(argc == 2, "Supply screenshot directory");
  const auto directory = std::filesystem::absolute(argv[1]);
  std::filesystem::create_directories(directory);
  remixapi_Interface api{};
  remixapi_InitializeLibraryInfo initialize{};
  initialize.sType = REMIXAPI_STRUCT_TYPE_INITIALIZE_LIBRARY_INFO;
  initialize.version = REMIXAPI_VERSION_MAKE(0, 1003, 0);
  ok(remixapi_InitializeLibrary(&initialize, &api));
  remixapi_StartupInfo startup{};
  startup.sType = REMIXAPI_STRUCT_TYPE_STARTUP_INFO;
  remix::test::windowSize(startup, 128, 128);
  ok(api.Startup(&startup));
  remixapi_BackendCapabilitiesEXT caps{};
  caps.structSize = sizeof(caps);
  ok(remixapi_GetBackendCapabilitiesEXT(&caps));
  if (!(caps.supportedBackends & 2)) {
    ok(api.Shutdown());
    return 77;
  }
  ok(api.SetConfigVariable("rtx.native.backend", "pathtrace"));
  ok(api.SetConfigVariable("rtx.native.vsync", "0"));
  auto config = [&](const char *key, const char *value) {
    ok(api.SetConfigVariable((std::string("rtx.native.pathtrace.") + key).c_str(), value));
  };
  for (const char *key : {"sharc", "sigma", "autoExposure", "bloom", "sky", "taa", "emissiveLights"})
    config(key, "0");
  config("denoiser", "reblur-sh"); // (portals are the temporal variants')
  config("primaryVisibility", "raster");
  config("upscaler", "off");
  config("accumulate", "0");
  config("bounces", "0");
  remixapi_CameraInfoParameterizedEXT parameters{};
  parameters.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO_PARAMETERIZED_EXT;
  parameters.right = {1, 0, 0};
  parameters.up = {0, 1, 0};
  parameters.forward = {0, 0, 1};
  parameters.aspect = 1;
  parameters.fovYInDegrees = 60;
  parameters.nearPlane = .1f;
  parameters.farPlane = 100;
  remixapi_CameraInfo camera{};
  camera.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO;
  camera.pNext = &parameters;
  // Black but for its own light.
  auto material = [&](uint64_t hash, remixapi_Float3D emission, void *next = nullptr) {
    remixapi_MaterialInfoOpaqueEXT opaque{};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.opacityConstant = 1;
    opaque.alphaTestType = 7;
    opaque.useDrawCallAlphaState = 1;
    remixapi_MaterialInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    info.pNext = next ? next : &opaque;
    info.hash = hash;
    info.emissiveIntensity = 1;
    info.emissiveColorConstant = emission;
    remixapi_MaterialHandle result{};
    ok(api.CreateMaterial(&info, &result));
    return result;
  };
  auto portal = [&](uint64_t hash, uint8_t index) {
    remixapi_MaterialInfoPortalEXT info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_PORTAL_EXT;
    info.rayPortalIndex = index;
    return material(hash, {0, 0, 0}, &info);
  };
  // A square facing along an axis, at plane.
  auto quad = [&](uint64_t hash, int axis, float plane, float half, remixapi_MaterialHandle surfaceMaterial, uint32_t color) {
    remixapi_HardcodedVertex v[4]{};
    for (int i = 0; i < 4; ++i) {
      v[i].position[axis] = plane;
      v[i].position[(axis + 1) % 3] = i == 0 || i == 3 ? -half : half;
      v[i].position[(axis + 2) % 3] = i < 2 ? -half : half;
      v[i].color = color;
    }
    const uint32_t indices[] = {0, 1, 2, 0, 2, 3};
    remixapi_MeshInfoSurfaceTriangles surface{};
    surface.vertices_values = v;
    surface.vertices_count = 4;
    surface.indices_values = indices;
    surface.indices_count = 6;
    surface.material = surfaceMaterial;
    remixapi_MeshInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
    info.hash = hash;
    info.surfaces_values = &surface;
    info.surfaces_count = 1;
    remixapi_MeshHandle result{};
    ok(api.CreateMesh(&info, &result));
    return result;
  };
  // The other place lies `away` along x: a dim blue pane, a green one and a red wall.
  constexpr float away = 40;
  const auto front = quad(11, 2, 6, 8, material(1, {0, 0, .2f}), 0x80ffffff),
             second = quad(12, 2, 8, 9, material(2, {0, .6f, 0}), 0x80ffffff),
             wall = quad(13, 2, 10, 10, material(3, {.6f, 0, 0}), ~0u);
  const remixapi_MeshHandle openings[] = {quad(14, 0, .02f, 1.4f, portal(4, 0), ~0u),
                                          quad(15, 0, .02f, 1.4f, portal(5, 1), ~0u)};
  bool through = false;
  auto frame = remix::test::preparedFrame([&] {
    ok(api.PumpEvents());
    // Past the portals, or in front of them: the pair maps by a move alone.
    parameters.position = {through ? 0 : away, 0, 0};
    ok(api.SetupCamera(&camera));
    auto draw = [&](remixapi_MeshHandle mesh, bool blended, const remixapi_Transform &transform) {
      remixapi_InstanceIdentityEXT identity{};
      identity.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
      identity.instanceId = reinterpret_cast<uintptr_t>(mesh);
      identity.rasterVisible = 1;
      remixapi_InstanceInfoBlendEXT blend{};
      blend.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT;
      blend.pNext = &identity;
      blend.alphaTestCompareOp = 7;
      blend.alphaBlendEnabled = blended;
      blend.srcColorBlendFactor = blend.srcAlphaBlendFactor = 6;
      blend.dstColorBlendFactor = blend.dstAlphaBlendFactor = 7;
      blend.writeMask = 15;
      blend.textureColorOperation = 3, blend.textureColorArg1Source = 1, blend.textureColorArg2Source = 2;
      blend.textureAlphaOperation = 3, blend.textureAlphaArg1Source = 1, blend.textureAlphaArg2Source = 2;
      remixapi_InstanceInfo instance{};
      instance.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
      instance.pNext = &blend;
      instance.mesh = mesh;
      instance.doubleSided = 1;
      instance.transform = transform;
      ok(api.DrawInstance(&instance));
    };
    const remixapi_Transform there = {{{1, 0, 0, away}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
    draw(wall, false, there);
    draw(second, true, there);
    draw(front, true, there);
    if (through) {
      // A portal's front is its +X, its up +Z: the near one faces the camera
      // (-z), its partner away along the view.
      draw(openings[0], false, {{{0, -1, 0, 0}, {0, 0, 1, 0}, {-1, 0, 0, 3}}});
      draw(openings[1], false, {{{0, 1, 0, away}, {0, 0, 1, 0}, {1, 0, 0, 3}}});
    }
    ok(api.Present(nullptr));
  });
  struct Colour {
    double c[3];
  };
  // The middle's mean linear colour.
  auto capture = [&](const std::string &label, bool portals) {
    through = portals;
    for (int i = 0; i < 16; ++i)
      frame();
    const auto file = (directory / (label + ".png")).string();
    ok(remix::test::requestScreenshot(api, file.c_str(), frame));
    frame();
    frame();
    int w, h, n;
    auto *data = stbi_load(file.c_str(), &w, &h, &n, 4);
    require(data && w == 128 && h == 128, "Portal glass capture unavailable");
    Colour mean{};
    for (int y = 48; y < 80; ++y)
      for (int x = 48; x < 80; ++x)
        for (int c = 0; c < 3; ++c)
          mean.c[c] += std::pow(data[(y * w + x) * 4 + c] / 255., 2.2) / (32 * 32);
    stbi_image_free(data);
    std::printf("%s: %.4f %.4f %.4f\n", label.c_str(), mean.c[0], mean.c[1], mean.c[2]);
    std::fflush(stdout);
    return mean;
  };
  for (const char *reuse : {"1", "0"}) {
    config("layerReuse", reuse);
    const std::string mode = std::string("reuse-") + reuse;
    const Colour direct = capture(mode + "-direct", false), seen = capture(mode + "-portal", true);
    require(direct.c[0] > .02 && direct.c[1] > .02 && direct.c[2] > .01, "A layer is missing in the direct view");
    for (int c = 0; c < 3; ++c)
      require(std::abs(seen.c[c] - direct.c[c]) < .1 * direct.c[c] + .003, "The panes differ through the portals");
  }
  ok(api.Shutdown());
  std::puts("Panes through portals passed");
  return 0;
}
