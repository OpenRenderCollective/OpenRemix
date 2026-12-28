// Additive sprites blended in linear light (remixapi_InstanceInfoSpriteEXT with
// LINEAR_ADD): many faint layers add up to the light they carry, in the world's
// and the view model's layer, depth-tested against the traced scene; without
// the flag, and with blending it does not apply to, nothing changes.
#include "runtime/prepared.h"
#include <array>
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
  void ok(remixapi_ErrorCode result) { require(!result, "Linear additive sprite API failure"); }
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
  remix::test::windowSize(startup, 256, 128);
  ok(api.Startup(&startup));
  ok(api.SetConfigVariable("rtx.native.pathtrace.autoExposure", "0"));
  ok(api.SetConfigVariable("rtx.native.pathtrace.bloom", "0"));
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
  for (const char *key : {"sharc", "sigma", "taa", "bounces"})
    config(key, "0");
  config("denoiser", "off");
  config("upscaler", "off");
  remixapi_CameraInfoParameterizedEXT parameters{};
  parameters.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO_PARAMETERIZED_EXT;
  parameters.right = {1, 0, 0};
  parameters.up = {0, 1, 0};
  parameters.forward = {0, 0, 1};
  parameters.aspect = 2;
  parameters.fovYInDegrees = 90;
  parameters.nearPlane = .1f;
  parameters.farPlane = 100;
  remixapi_CameraInfo camera{};
  camera.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO;
  camera.pNext = &parameters;
  auto material = [&](uint64_t hash) {
    remixapi_MaterialInfoOpaqueEXT opaque{};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.albedoConstant = {1, 1, 1};
    opaque.opacityConstant = 1;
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
  // A quad facing the camera at depth z, from x0 to x1 of the view's width
  // (-1 .. 1) and over its middle half in height.
  auto quad = [&](uint64_t hash, remixapi_MaterialHandle material, float z, float x0, float x1, uint32_t color,
                  float height = .5f) {
    remixapi_HardcodedVertex vertices[4]{};
    for (unsigned i = 0; i < 4; ++i) {
      vertices[i].position[0] = (i == 0 || i == 3 ? x0 : x1) * 2 * z;
      vertices[i].position[1] = (i < 2 ? -height : height) * z;
      vertices[i].position[2] = z;
      vertices[i].color = color;
    }
    uint32_t indices[] = {0, 2, 1, 0, 3, 2};
    remixapi_MeshInfoSurfaceTriangles surface{};
    surface.vertices_values = vertices;
    surface.vertices_count = 4;
    surface.indices_values = indices;
    surface.indices_count = 6;
    surface.material = material;
    remixapi_MeshInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
    info.hash = hash;
    info.surfaces_values = &surface;
    info.surfaces_count = 1;
    remixapi_MeshHandle result{};
    ok(api.CreateMesh(&info, &result));
    return result;
  };
  require(!remixapi_SpriteLinearAddSupportedEXT(), "LINEAR_ADD is not reported as supported");
  const auto white = material(1);
  // An unlit wall 3 units away (black, whatever the tone mapping).
  const auto wall = quad(2, white, 3, -1, 1, 0xffffffff, 1);
  // A grey base under half of each stack is an opaque overlay (display value
  // 0x60); the stacks are twenty layers of alpha 4/255 of full green.
  constexpr int layers = 20;
  constexpr float alpha = 4 / 255.f, grey = 0x60 / 255.f;
  const auto base = quad(3, white, 2.9f, -1, 1, 0xff606060, .25f);
  const auto left = quad(4, white, 2.8f, -.9f, -.6f, 0x0400ff00);
  const auto middle = quad(5, white, 2.8f, -.4f, -.1f, 0x0400ff00);
  const auto hidden = quad(6, white, 3.2f, .1f, .4f, 0x0400ff00);
  const auto blended = quad(7, white, 2.8f, .6f, .9f, 0x8000ff00);
  bool flagged = true, viewModel = false;
  auto frame = remix::test::preparedFrame([&] {
    ok(api.PumpEvents());
    camera.type = REMIXAPI_CAMERA_TYPE_WORLD;
    ok(api.SetupCamera(&camera));
    if (viewModel) {
      camera.type = REMIXAPI_CAMERA_TYPE_VIEW_MODEL;
      ok(api.SetupCamera(&camera));
    }
    remixapi_InstanceIdentityEXT identity{};
    identity.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
    identity.rasterVisible = 1;
    remixapi_InstanceInfo instance{};
    instance.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
    instance.doubleSided = 1;
    for (int i = 0; i < 3; ++i)
      instance.transform.matrix[i][i] = 1;
    identity.instanceId = 1;
    instance.pNext = &identity;
    instance.mesh = wall;
    ok(api.DrawInstance(&instance));
    identity.instanceId = 0;
    identity.classification = REMIXAPI_INSTANCE_RASTER_ONLY_EXT;
    const auto overlay = [&](remixapi_MeshHandle mesh, uint32_t destination, bool sprited, bool gun) {
      remixapi_InstanceInfoBlendEXT blend{};
      blend.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT;
      blend.alphaTestCompareOp = 7;
      blend.alphaBlendEnabled = 1;
      blend.srcColorBlendFactor = blend.srcAlphaBlendFactor = 6;
      blend.dstColorBlendFactor = blend.dstAlphaBlendFactor = destination;
      blend.writeMask = 15;
      blend.textureColorOperation = 3, blend.textureColorArg1Source = 1, blend.textureColorArg2Source = 2;
      blend.textureAlphaOperation = 3, blend.textureAlphaArg1Source = 1, blend.textureAlphaArg2Source = 2;
      identity.pNext = &blend;
      remixapi_InstanceInfoSpriteEXT sprite{};
      sprite.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_SPRITE_EXT;
      sprite.pNext = &identity;
      sprite.flags = REMIXAPI_SPRITE_LINEAR_ADD_EXT;
      instance.pNext = sprited ? static_cast<void *>(&sprite) : static_cast<void *>(&identity);
      instance.mesh = mesh;
      instance.categoryFlags = gun ? REMIXAPI_INSTANCE_CATEGORY_BIT_VIEW_MODEL : 0;
      ok(api.DrawInstance(&instance));
    };
    overlay(base, 7, false, false);
    for (int i = 0; i < layers; ++i) {
      overlay(left, 1, flagged, viewModel);
      overlay(middle, 1, false, viewModel);
      if (!viewModel)
        overlay(hidden, 1, flagged, false);
    }
    overlay(blended, 7, flagged, viewModel); // not additive: the flag does nothing
    identity.pNext = nullptr;
    ok(api.Present(nullptr));
  });
  // Green of each stack over the black wall (x = -.75, -.25, .25, .75 of the
  // width, above the grey band), then over the grey band.
  auto capture = [&](const std::string &label) {
    for (unsigned i = 0; i < 8; ++i)
      frame();
    const auto file = (directory / (label + ".png")).string();
    ok(remix::test::requestScreenshot(api, file.c_str(), frame));
    frame();
    frame();
    int w, h, channels;
    auto *data = stbi_load(file.c_str(), &w, &h, &channels, 4);
    require(data && w == 256 && h == 128, "Linear additive sprite capture unavailable");
    std::array<float, 8> result{};
    for (int sample = 0; sample < 8; ++sample)
      for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 8; ++x)
          result[sample] +=
              data[((sample < 4 ? h * 5 / 16 : h / 2) + y - 2) * w * 4 + (sample % 4 * 64 + 28 + x) * 4 + 1] /
              (255.f * 32);
    stbi_image_free(data);
    std::printf("%s: black %.3f %.3f %.3f %.3f, grey %.3f %.3f %.3f %.3f\n", label.c_str(), result[0], result[1],
                result[2], result[3], result[4], result[5], result[6], result[7]);
    return result;
  };
  const auto matches = [](float a, float b) { return std::abs(a - b) < .012f; };
  const auto linear = [](float below) { return std::pow(std::pow(below, 2.2f) + layers * alpha, 1 / 2.2f); };
  for (const char *primary : {"ray", "raster"})
    for (const bool gun : {false, true}) {
      config("primaryVisibility", primary);
      viewModel = gun;
      const auto label = std::string(primary) + (gun ? "-viewmodel" : "-world");
      flagged = false;
      const auto plain = capture(label + "-plain");
      flagged = true;
      const auto value = capture(label + "-linear");
      require(matches(plain[0], layers * alpha) && matches(plain[4], grey + layers * alpha),
              "Sprites without the flag do not add display values");
      require(matches(value[0], linear(0)), "LINEAR_ADD over black is not the light's sum");
      require(matches(value[4], linear(grey)), "LINEAR_ADD over grey is not the frame plus the light's sum");
      require(matches(value[2], 0) && matches(value[6], grey), "LINEAR_ADD sprites behind the wall show");
      for (const int other : {1, 3, 5, 7})
        require(matches(value[other], plain[other]), "LINEAR_ADD changed another overlay");
    }
  ok(api.Shutdown());
  std::puts("Linear additive sprite overlays passed");
  return 0;
}
