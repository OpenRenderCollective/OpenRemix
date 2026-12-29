// A light the player carries (remixapi_LightInfo::ignoreFirstPersonPlayerShadow)
// with the player's own body casting shadows (playerModelShadows): the body
// about the light does not shadow it, a prop in the same place does, and any
// other light is shadowed by both. On the surface the camera sees and at a
// bounce, with the queues that trace a bounce's shadow rays apart.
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
  void ok(remixapi_ErrorCode result) { require(!result, "Carried light API failure"); }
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
  for (const char *key : {"sharc", "sigma", "taa", "sky", "autoExposure", "bloom", "localDenoiser", "localRange"})
    config(key, "0");
  config("denoiser", "off");
  config("upscaler", "off");
  config("accumulate", "1");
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
  remixapi_MaterialInfoOpaqueEXT opaque{};
  opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
  opaque.albedoConstant = {.8f, .8f, .8f};
  opaque.opacityConstant = opaque.roughnessConstant = 1;
  opaque.alphaTestType = 7;
  remixapi_MaterialInfo materialInfo{};
  materialInfo.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
  materialInfo.pNext = &opaque;
  materialInfo.hash = 1;
  remixapi_MaterialHandle white{};
  ok(api.CreateMaterial(&materialInfo, &white));
  // What stands by the light is black: lit from so near, it would light the walls.
  opaque.albedoConstant = {0, 0, 0};
  materialInfo.hash = 7;
  remixapi_MaterialHandle black{};
  ok(api.CreateMaterial(&materialInfo, &black));
  auto quad = [&](uint64_t hash, float z, float half, remixapi_MaterialHandle material) {
    remixapi_HardcodedVertex v[4]{};
    for (int i = 0; i < 4; ++i) {
      v[i].position[0] = i == 0 || i == 3 ? -half : half;
      v[i].position[1] = i < 2 ? -half : half;
      v[i].position[2] = z;
      v[i].color = 0xffffffff;
    }
    const uint32_t indices[] = {0, 1, 2, 0, 2, 3};
    remixapi_MeshInfoSurfaceTriangles surface{};
    surface.vertices_values = v;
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
  // The wall the camera sees, one behind the camera, and the player's body: a
  // small sheet between the light and the wall it shines on, to either side.
  const auto front = quad(2, 4, 6, white), back = quad(3, -4, 6, white);
  const auto ahead = quad(4, .4f, .35f, black), behind = quad(5, -.4f, .35f, black);
  remixapi_LightInfoSphereEXT sphere{};
  sphere.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_SPHERE_EXT;
  sphere.radius = .02f;
  sphere.shaping_hasvalue = 1;
  sphere.shaping_value.coneAngleDegrees = 30;
  remixapi_LightInfo light{};
  light.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO;
  light.pNext = &sphere;
  light.hash = 6;
  sphere.shaping_value.direction = {0, 0, 1};
  remixapi_LightHandle handle{};
  ok(api.CreateLight(&light, &handle));
  bool bounce = false;
  enum { None, Body, Prop } held = None;
  auto frame = remix::test::preparedFrame([&] {
    ok(api.PumpEvents());
    ok(api.SetupCamera(&camera));
    ok(api.DrawLightInstance(handle));
    auto draw = [&](remixapi_MeshHandle mesh, uint32_t categories) {
      remixapi_InstanceIdentityEXT identity{};
      identity.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
      identity.instanceId = reinterpret_cast<uintptr_t>(mesh);
      identity.rasterVisible = !categories;
      remixapi_InstanceInfo instance{};
      instance.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
      instance.pNext = &identity;
      instance.mesh = mesh;
      instance.categoryFlags = categories;
      instance.doubleSided = 1;
      for (int i = 0; i < 3; ++i)
        instance.transform.matrix[i][i] = 1;
      ok(api.DrawInstance(&instance));
    };
    draw(front, 0);
    draw(back, 0);
    if (held != None)
      draw(bounce ? behind : ahead, held == Body ? REMIXAPI_INSTANCE_CATEGORY_BIT_THIRD_PERSON_PLAYER_BODY : 0);
    ok(api.Present(nullptr));
  });
  // The image's mean linear light.
  auto capture = [&](const std::string &label, decltype(held) what, bool shadows, bool carried) {
    held = what;
    config("playerModelShadows", shadows ? "1" : "0");
    sphere.shaping_value.direction = {0, 0, bounce ? -1.f : 1.f};
    const float radiance = bounce ? 60000.f : 6000.f;
    light.radiance = {radiance, radiance, radiance};
    light.ignoreFirstPersonPlayerShadow = carried;
    ok(api.UpdateLightDefinition(handle, &light));
    for (int i = 0; i < 24; ++i)
      frame();
    const auto file = (directory / (label + ".png")).string();
    ok(remix::test::requestScreenshot(api, file.c_str(), frame));
    frame();
    frame();
    int w, h, n;
    auto *data = stbi_load(file.c_str(), &w, &h, &n, 4);
    require(data && w == 128 && h == 128, "Carried light capture unavailable");
    double sum = 0;
    for (int y = 0; y < h; ++y)
      for (int x = 0; x < w; ++x)
        sum += std::pow(data[(y * w + x) * 4 + 1] / 255., 2.2);
    stbi_image_free(data);
    const double mean = sum / (w * h);
    std::printf("%s: %.4f\n", label.c_str(), mean);
    std::fflush(stdout);
    return mean;
  };
  struct Mode {
    const char *name;
    bool bounce;
    const char *restir, *wavefront, *localQueue;
  };
  for (const Mode &mode : {Mode{"direct", false, "0", "0", "0"}, Mode{"restir", false, "1", "0", "0"},
                           Mode{"bounce", true, "0", "0", "0"}, Mode{"bounce-shadow-queue", true, "0", "1", "0"},
                           Mode{"bounce-local-queue", true, "0", "1", "1"}}) {
    bounce = mode.bounce;
    config("bounces", bounce ? "2" : "0");
    config("restir", mode.restir);
    config("wavefrontIndirect", mode.wavefront);
    config("wavefrontLocalQueue", mode.localQueue);
    const std::string name = mode.name;
    const double open = capture(name + "-open", None, true, false);
    require(open > .01 && open < .9, "The light does not reach the wall");
    const auto lit = [&](double value) { return std::abs(value - open) < .15 * open; };
    const auto dark = [&](double value) { return value < .3 * open; };
    require(lit(capture(name + "-body-off", Body, false, false)), "The body casts a shadow with playerModelShadows off");
    require(dark(capture(name + "-body", Body, true, false)), "The body does not shadow a light it does not carry");
    require(lit(capture(name + "-body-carried", Body, true, true)), "The body shadows the light it carries");
    if (bounce) // (one ahead of the camera hides the wall)
      require(dark(capture(name + "-prop-carried", Prop, true, true)), "A prop does not shadow a carried light");
  }
  ok(api.Shutdown());
  std::puts("Carried lights passed");
  return 0;
}
