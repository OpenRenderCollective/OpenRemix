// Glass under primary surface replacement (translucentPsr): a pane's own diffuse
// coat is lit as a surface. Shut in a black box under a bright sky it is dark:
// where the radiance cache had no cell it took the sky unshadowed, and panes
// showed flickering squares. With the box open the sky lights it.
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
  void ok(remixapi_ErrorCode result) { require(!result, "Glass coat API failure"); }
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
  for (const char *key : {"sharc", "sigma", "autoExposure", "bloom"})
    config(key, "0");
  config("denoiser", "reblur-sh");
  config("primaryVisibility", "raster");
  config("upscaler", "off");
  config("accumulate", "0");
  config("bounces", "2");
  remixapi_CameraInfoParameterizedEXT parameters{};
  parameters.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO_PARAMETERIZED_EXT;
  parameters.right = {1, 0, 0};
  parameters.up = {0, 1, 0};
  parameters.forward = {0, 0, 1};
  parameters.aspect = 1;
  parameters.fovYInDegrees = 60;
  parameters.nearPlane = .1f;
  parameters.farPlane = 100;
  remixapi_CameraEnvironmentEXT environment{};
  environment.sType = REMIXAPI_STRUCT_TYPE_CAMERA_ENVIRONMENT_EXT;
  environment.enabled = 1;
  environment.radiance = {1, 1, 1};
  parameters.pNext = &environment;
  remixapi_CameraInfo camera{};
  camera.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO;
  camera.pNext = &parameters;
  auto material = [&](uint64_t hash, float albedo, float roughness) {
    remixapi_MaterialInfoOpaqueEXT opaque{};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.albedoConstant = {albedo, albedo, albedo};
    opaque.opacityConstant = 1;
    opaque.roughnessConstant = roughness;
    opaque.alphaTestType = 7;
    opaque.useDrawCallAlphaState = 1;
    remixapi_MaterialInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    info.pNext = &opaque;
    info.hash = hash;
    remixapi_MaterialHandle result{};
    ok(api.CreateMaterial(&info, &result));
    return result;
  };
  // (No roughness: not PBR, or its specular floor would reflect a little.)
  const auto black = material(1, 0, 0), glass = material(2, .8f, .2f);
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
  // The box about the camera, its wall behind the camera last; the pane at half alpha.
  const remixapi_MeshHandle walls[] = {quad(3, 0, -4, 4.1f, black, ~0u), quad(4, 0, 4, 4.1f, black, ~0u),
                                       quad(5, 1, -4, 4.1f, black, ~0u), quad(6, 1, 4, 4.1f, black, ~0u),
                                       quad(7, 2, 4, 4.1f, black, ~0u),  quad(8, 2, -4, 4.1f, black, ~0u)};
  const auto pane = quad(9, 2, 2, 1.5f, glass, 0x80ffffff);
  bool open = false;
  auto frame = remix::test::preparedFrame([&] {
    ok(api.PumpEvents());
    ok(api.SetupCamera(&camera));
    auto draw = [&](remixapi_MeshHandle mesh, bool blended) {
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
      for (int i = 0; i < 3; ++i)
        instance.transform.matrix[i][i] = 1;
      ok(api.DrawInstance(&instance));
    };
    for (int i = 0; i < (open ? 5 : 6); ++i)
      draw(walls[i], false);
    draw(pane, true);
    ok(api.Present(nullptr));
  });
  // The pane's mean linear light.
  auto capture = [&](const std::string &label, bool opened, bool psr) {
    open = opened;
    config("translucentPsr", psr ? "1" : "0");
    for (int i = 0; i < 32; ++i)
      frame();
    const auto file = (directory / (label + ".png")).string();
    ok(remix::test::requestScreenshot(api, file.c_str(), frame));
    frame();
    frame();
    int w, h, n;
    auto *data = stbi_load(file.c_str(), &w, &h, &n, 4);
    require(data && w == 128 && h == 128, "Glass coat capture unavailable");
    double sum = 0;
    for (int y = 32; y < 96; ++y)
      for (int x = 32; x < 96; ++x)
        sum += std::pow(data[(y * w + x) * 4 + 1] / 255., 2.2);
    stbi_image_free(data);
    const double mean = sum / (64 * 64);
    std::printf("%s: %.4f\n", label.c_str(), mean);
    std::fflush(stdout);
    return mean;
  };
  const double sheet = capture("open-sheet", true, false), lit = capture("open-psr", true, true);
  require(lit > .02, "The sky does not light the pane in the open box");
  require(std::abs(lit - sheet) < .35 * sheet, "The pane replaced is not lit as the sheet is");
  require(capture("shut-sheet", false, false) < .002, "The box is not dark");
  require(capture("shut-psr", false, true) < .002, "The sky lights the glass through the box");
  ok(api.Shutdown());
  std::puts("Glass coat under primary surface replacement passed");
  return 0;
}
