// Paint on the surfaces of a path-traced frame
// (REMIXAPI_HOST_TARGET_SURFACE_PAINT_EXT): a host draw colours a wall, under
// the glowing sheet in front of its left half, whose own light stays as it was;
// the depth the draw samples is the wall's behind the sheet too.
#include "runtime/host_pass_shaders.h"
#include "runtime/prepared.h"
#include <remix/remix_native_ext.h>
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

  struct Image {
    int width = 0, height = 0;
    std::vector<unsigned char> pixels;
    // Mean RGB around a point given as fractions of the image.
    std::array<float, 3> at(float u, float v) const {
      std::array<float, 3> sum = {};
      for (int dy = -4; dy <= 4; ++dy)
        for (int dx = -4; dx <= 4; ++dx)
          for (int c = 0; c < 3; ++c)
            sum[c] += pixels[(size_t(int(v * height) + dy) * width + int(u * width) + dx) * 4 + c] / 81.f;
      return sum;
    }
  };
  float difference(const std::array<float, 3> &a, const std::array<float, 3> &b) {
    return std::max({std::abs(a[0] - b[0]), std::abs(a[1] - b[1]), std::abs(a[2] - b[2])});
  }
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
  remixapi_HostPassStatisticsEXT stats{};
  stats.structSize = sizeof(stats);
  ok(remixapi_GetHostPassStatisticsEXT(&stats));
  if (!(caps.supportedBackends & 2) || !(stats.passFlags & REMIXAPI_HOST_PASS_SURFACE_PAINT_EXT)) {
    ok(api.Shutdown());
    return 77;
  }
  auto config = [&](const char *key, const char *value) {
    ok(api.SetConfigVariable((std::string("rtx.native.pathtrace.") + key).c_str(), value));
  };
  ok(remixapi_SetConfigDefaultEXT("rtx.native.hdr", "0"));
  ok(api.SetConfigVariable("rtx.native.vsync", "0"));
  ok(api.SetConfigVariable("rtx.native.asyncPresent", "0")); // the statistics read after a Present are its frame's
  for (const char *key : {"autoExposure", "bloom", "sigma", "sharc"})
    config(key, "0");
  config("upscaler", "off");
  config("denoiser", "off");
  config("taa", "1"); // the composition with a resolve, under the camera's jitter
  config("bounces", "0");
  ok(api.SetConfigVariable("rtx.native.backend", "pathtrace"));

  uint64_t id = 0x300;
  auto quad = [&](remixapi_Float3D albedo, float alpha, remixapi_Float3D emission, float size) {
    remixapi_MaterialInfoOpaqueEXT opaque{};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.albedoConstant = albedo;
    opaque.opacityConstant = alpha;
    opaque.roughnessConstant = 1;
    opaque.alphaTestType = 7;
    remixapi_MaterialInfo material{};
    material.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    material.pNext = &opaque;
    material.hash = id++;
    material.emissiveColorConstant = emission;
    material.emissiveIntensity = 1;
    remixapi_MaterialHandle surfaceMaterial{};
    ok(api.CreateMaterial(&material, &surfaceMaterial));
    remixapi_HardcodedVertex vertices[4]{};
    for (unsigned i = 0; i < 4; ++i) {
      vertices[i].position[0] = i == 0 || i == 3 ? -size : size;
      vertices[i].position[1] = i < 2 ? -size : size;
      vertices[i].normal[2] = -1;
      vertices[i].color = 0xffffffff;
    }
    const uint32_t indices[] = {0, 2, 1, 0, 3, 2};
    remixapi_MeshInfoSurfaceTriangles surface{};
    surface.vertices_values = vertices;
    surface.vertices_count = 4;
    surface.indices_values = indices;
    surface.indices_count = 6;
    surface.material = surfaceMaterial;
    remixapi_MeshInfo mesh{};
    mesh.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
    mesh.hash = id++;
    mesh.surfaces_values = &surface;
    mesh.surfaces_count = 1;
    remixapi_MeshHandle handle{};
    ok(api.CreateMeshBatched(&mesh, &handle));
    return handle;
  };
  // A glowing grey wall 5 units away, a glowing blue sheet 3 units away (its
  // albedo also tints what it lets through).
  const auto wall = quad({.5f, .5f, .5f}, 1, {.3f, .3f, .3f}, 20);
  const auto sheet = quad({.8f, .8f, .8f}, .5f, {0, 0, .3f}, 10);

  remixapi_HostShaderInfoEXT shader{};
  shader.sType = REMIXAPI_STRUCT_TYPE_HOST_SHADER_INFO_EXT;
  shader.stage = REMIXAPI_HOST_SHADER_VERTEX_EXT;
  shader.code = kVertex;
  shader.codeBytes = sizeof(kVertex);
  remixapi_HostShaderHandleEXT vertex = 0, fragment = 0;
  ok(remixapi_RegisterHostShaderEXT(&shader, &vertex));
  const remixapi_HostShaderBindingEXT bindings[] = {{10, REMIXAPI_HOST_BINDING_UNIFORM_BUFFER_EXT},
                                                    {13, REMIXAPI_HOST_BINDING_SAMPLER_EXT}};
  shader.stage = REMIXAPI_HOST_SHADER_FRAGMENT_EXT;
  shader.code = kFragment;
  shader.codeBytes = sizeof(kFragment);
  shader.bindings = bindings;
  shader.bindingCount = 2;
  shader.pushConstantBytes = 16;
  ok(remixapi_RegisterHostShaderEXT(&shader, &fragment));

  // The paint: the frame's upper half (y up), (.5, 0, 0) as a constant, or a
  // tenth of the sampled depth in red: the same where that is the wall's.
  enum Paint { kNone, kConstant, kDepth } paint = kNone;
  const float upper[] = {-1, 0, 1, 0, 1, 1, -1, 1}, zero[4] = {0, 0, 0, 0};
  const uint32_t indices[] = {0, 1, 2, 0, 2, 3};
  const float constants[2][8] = {{.5f, 0, 0, 1, 1, 0, 0, 0}, {0, 0, 0, 0, 0, .1f, 0, 0}};
  auto submit = [&] {
    const remixapi_HostPassVertexBindingEXT positions{upper, sizeof(upper), 8};
    const remixapi_HostPassAttributeEXT attribute{0, 0, 103 /* VK_FORMAT_R32G32_SFLOAT */, 0};
    const remixapi_HostPassBufferEXT buffer{10, constants[paint == kDepth], sizeof(constants[0])};
    const remixapi_HostPassSamplerEXT depth{13, REMIXAPI_HOST_TARGET_VIEW_OPAQUE_DEPTH_EXT, 0, 1, 1};
    remixapi_HostPassEXT pass{};
    pass.kind = REMIXAPI_HOST_PASS_DRAW_EXT;
    pass.target = REMIXAPI_HOST_TARGET_SURFACE_PAINT_EXT;
    pass.vertexShader = vertex;
    pass.fragmentShader = fragment;
    pass.buffers = &buffer;
    pass.samplers = &depth;
    pass.bufferCount = pass.samplerCount = 1;
    pass.pushConstants = zero;
    pass.pushConstantBytes = sizeof(zero);
    pass.vertexBindings = &positions;
    pass.attributes = &attribute;
    pass.vertexBindingCount = pass.attributeCount = 1;
    pass.indices = indices;
    pass.indexCount = 6;
    pass.srcColorBlend = pass.srcAlphaBlend = 1; // ONE
    pass.colorWriteMask = 0xf;
    const uint32_t always = REMIXAPI_HOST_PASS_ALWAYS_EXT;
    remixapi_HostPassListFlagsEXT flags{};
    flags.sType = REMIXAPI_STRUCT_TYPE_HOST_PASS_LIST_FLAGS_EXT;
    flags.flags = &always;
    flags.flagCount = 1;
    remixapi_HostPassListEXT list{};
    list.sType = REMIXAPI_STRUCT_TYPE_HOST_PASS_LIST_EXT;
    list.pNext = &flags;
    list.passes = &pass;
    list.passCount = paint != kNone;
    ok(remixapi_SubmitHostPassesEXT(&list));
  };
  auto draw = [&](remixapi_MeshHandle mesh, uint64_t identity, float x, float z, bool blended) {
    remixapi_InstanceIdentityEXT stable{};
    stable.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
    stable.instanceId = identity;
    stable.rasterVisible = 1;
    remixapi_InstanceInfoBlendEXT blend{};
    blend.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT;
    blend.pNext = &stable;
    blend.alphaBlendEnabled = blended;
    blend.srcColorBlendFactor = 6; // VK_BLEND_FACTOR_SRC_ALPHA
    blend.dstColorBlendFactor = 7; // VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA
    remixapi_InstanceInfo instance{};
    instance.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
    instance.pNext = &blend;
    instance.mesh = mesh;
    instance.doubleSided = 1;
    for (int i = 0; i < 3; ++i)
      instance.transform.matrix[i][i] = 1;
    instance.transform.matrix[0][3] = x;
    instance.transform.matrix[2][3] = z;
    ok(api.DrawInstance(&instance));
  };
  auto frame = remix::test::preparedFrame([&] {
    ok(api.PumpEvents());
    remixapi_CameraInfoParameterizedEXT view{};
    view.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO_PARAMETERIZED_EXT;
    view.forward = {0, 0, 1};
    view.up = {0, 1, 0};
    view.right = {1, 0, 0};
    view.aspect = 4.f / 3;
    view.fovYInDegrees = 60;
    view.nearPlane = .05f;
    view.farPlane = 100;
    remixapi_CameraInfo camera{};
    camera.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO;
    camera.pNext = &view;
    ok(api.SetupCamera(&camera));
    draw(wall, 1, 0, 5, false);
    draw(sheet, 2, -10, 3, true); // its right edge at the centre
    submit();
    ok(api.Present(nullptr));
  });
  auto capture = [&](Paint what, const char *name) {
    paint = what;
    // Until the paint's pipeline has compiled, its draw is skipped.
    for (int i = 0; i < 3000; ++i) {
      frame();
      ok(remixapi_GetHostPassStatisticsEXT(&stats));
      if (i > 40 && (what == kNone || stats.draws))
        break;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    require(what == kNone || (stats.draws == 1 && stats.skipped == 0), "The paint was drawn");
    for (int i = 0; i < 40; ++i)
      frame();
    const auto path = (directory / (std::string(name) + ".png")).string();
    std::filesystem::remove(path);
    ok(api.RequestPresentedScreenshot(path.c_str()));
    for (int i = 0; i < 300 && !std::filesystem::exists(path); ++i)
      frame();
    Image image;
    int channels = 0;
    stbi_uc *pixels = nullptr; // null while the file is still being written
    for (int i = 0; i < 500 && !pixels; ++i) {
      frame();
      if (!(pixels = stbi_load(path.c_str(), &image.width, &image.height, &channels, 4)))
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    require(pixels && image.width > 64 && image.height > 64, "Missing captured image");
    image.pixels.assign(pixels, pixels + size_t(image.width) * image.height * 4);
    stbi_image_free(pixels);
    return image;
  };
  for (const char *visibility : {"raster", "ray"}) {
    config("primaryVisibility", visibility);
    const auto plain = capture(kNone, (std::string(visibility) + "-plain").c_str());
    const auto painted = capture(kConstant, (std::string(visibility) + "-painted").c_str());
    const auto deep = capture(kDepth, (std::string(visibility) + "-depth").c_str());
    const auto cleared = capture(kNone, (std::string(visibility) + "-cleared").c_str());
    const float left = .25f, right = .75f, up = .25f, down = .75f;
    for (const auto &[name, image] : {std::pair{"plain", &plain}, {"painted", &painted}, {"depth", &deep}})
      for (float x : {left, right}) {
        const auto c = image->at(x, up);
        std::printf("%s %s, %s: %.0f %.0f %.0f\n", visibility, name, x == left ? "under the sheet" : "bare wall", c[0],
                    c[1], c[2]);
      }
    require(plain.at(right, up)[1] > 60 && plain.at(left, up)[1] > 30, "The wall is seen, also through the sheet");
    const auto bare = painted.at(right, up), covered = painted.at(left, up);
    require(bare[0] > 30 && bare[1] < .5f * bare[0] && bare[2] < .5f * bare[0], "The bare wall is painted red");
    require(covered[1] < .5f * plain.at(left, up)[1], "The wall is painted behind the sheet");
    require(covered[2] > 1.5f * covered[1] && covered[2] > 40, "The sheet's own light is not painted");
    for (float x : {left, right}) {
      require(difference(cleared.at(x, up), plain.at(x, up)) < 4, "The paint goes with its draw on a still scene");
      require(difference(painted.at(x, down), plain.at(x, down)) < 4, "Nothing is painted outside the draw");
      require(difference(painted.at(x, up), deep.at(x, up)) < 4, "The sampled depth is the wall's");
    }
  }
  ok(api.Shutdown());
  std::printf("surface paint test passed\n");
  return 0;
}
