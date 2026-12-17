#include "runtime/prepared.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <filesystem>
#include <remix/remix_native_ext.h>
#include <string>
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include <image/stb_image.h>
void require(bool v, const char *why) {
  if (!v) {
    std::fprintf(stderr, "%s\n", why);
    std::exit(1);
  }
}
int failures = 0;
void expect(bool v, const char *why) {
  if (!v) {
    std::fprintf(stderr, "%s\n", why);
    ++failures;
  }
}
void ok(remixapi_ErrorCode code) {
  if (code) {
    std::fprintf(stderr, "OpenPBR API error %x\n", unsigned(code));
    std::exit(1);
  }
}
int main(int argc, char **argv) {
  require(argc == 2, "Supply OpenPBR screenshot directory");
  auto directory = std::filesystem::absolute(argv[1]);
  std::filesystem::create_directories(directory);
  remixapi_Interface api{};
  remixapi_InitializeLibraryInfo init{};
  init.sType = REMIXAPI_STRUCT_TYPE_INITIALIZE_LIBRARY_INFO;
  init.version = REMIXAPI_VERSION_MAKE(0, 1003, 0);
  ok(remixapi_InitializeLibrary(&init, &api));
  remixapi_StartupInfo startup{};
  startup.sType = REMIXAPI_STRUCT_TYPE_STARTUP_INFO;
#if !defined(_WIN32)
  startup.windowWidth = startup.windowHeight = 64;
#endif
  ok(api.Startup(&startup));
  ok(api.SetConfigVariable("rtx.native.hdr", "0"));
  // These fixtures measure the unexposed lighting/display contract.
  ok(api.SetConfigVariable("rtx.native.pathtrace.autoExposure", "0"));
  ok(api.SetConfigVariable("rtx.native.pathtrace.bloom", "0"));
  ok(api.SetConfigVariable("rtx.native.pathtrace.upscaler", "off"));
  remixapi_BackendCapabilitiesEXT caps{};
  caps.structSize = sizeof(caps);
  ok(remixapi_GetBackendCapabilitiesEXT(&caps));
  if (!(caps.supportedBackends & 2)) {
    std::printf("OpenPBR unavailable: %s\n", caps.unavailableReason);
    ok(api.Shutdown());
    return 77;
  }
  ok(api.SetConfigVariable("rtx.native.backend", "pathtrace"));
  ok(api.SetConfigVariable("rtx.native.vsync", "0"));
  auto config = [&](const char *key, const char *value) {
    ok(api.SetConfigVariable((std::string("rtx.native.pathtrace.") + key).c_str(), value));
  };
  for (const char *key : {"taa", "sharc", "sigma"})
    config(key, "0");
  config("denoiser", "off");
  config("samples", "16");
  config("bounces", "1");
  config("accumulate", "1");
  remixapi_CameraEnvironmentEXT environment{};
  environment.sType = REMIXAPI_STRUCT_TYPE_CAMERA_ENVIRONMENT_EXT;
  environment.enabled = 1;
  environment.radiance = {.15f, .25f, .35f};
  remixapi_CameraInfo camera{};
  camera.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO;
  camera.pNext = &environment;
  for (int i = 0; i < 4; ++i)
    camera.view[i][i] = camera.projection[i][i] = 1;
  remixapi_LightInfoDistantEXT distant{};
  distant.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DISTANT_EXT;
  distant.direction = {.6f, 0, .8f};
  remixapi_LightInfo light{};
  light.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO;
  light.pNext = &distant;
  light.hash = 1;
  light.radiance = {1, 1, 1};
  remixapi_LightHandle sun;
  ok(api.CreateLight(&light, &sun));
  // A dome on a quad facing the camera: every angle to the view from
  // head-on (the centre) to grazing (the rim), under one sun and a sky.
  constexpr int grid = 128;
  std::vector<remixapi_HardcodedVertex> vertices((grid + 1) * (grid + 1));
  std::vector<uint32_t> indices;
  for (int y = 0; y <= grid; ++y)
    for (int x = 0; x <= grid; ++x) {
      auto &v = vertices[y * (grid + 1) + x];
      const float u = 2.f * x / grid - 1, w = 2.f * y / grid - 1;
      v.position[0] = u;
      v.position[1] = w;
      const float r2 = u * u + w * w, depth = std::sqrt(std::max(1 - r2, 0.f));
      v.position[2] = .95f - .9f * depth;
      v.normal[0] = r2 < 1 ? u : 0;
      v.normal[1] = r2 < 1 ? w : 0;
      v.normal[2] = r2 < 1 ? -std::max(depth, .05f) / .9f : -1;
      const float length = std::sqrt(v.normal[0] * v.normal[0] + v.normal[1] * v.normal[1] + v.normal[2] * v.normal[2]);
      for (float &n : v.normal)
        n /= length;
      v.texcoord[0] = .5f * u + .5f;
      v.texcoord[1] = .5f * w + .5f;
      v.color = 0xffffffff;
    }
  for (int y = 0; y < grid; ++y)
    for (int x = 0; x < grid; ++x) {
      const uint32_t a = y * (grid + 1) + x, b = a + 1, c = a + grid + 1, d = c + 1;
      indices.insert(indices.end(), {a, b, d, a, d, c});
    }
  remixapi_MaterialInfoOpaqueEXT opaque{};
  opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
  opaque.albedoConstant = {.6f, .6f, .6f};
  opaque.opacityConstant = 1;
  opaque.alphaTestType = 7;
  opaque.roughnessConstant = .5f;
  opaque.metallicConstant = 0;
  remixapi_MaterialInfoPbrEXT pbr{};
  pbr.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_PBR_EXT;
  pbr.pNext = &opaque;
  pbr.enabled = 1;
  remixapi_MaterialOpenPbrEXT defaults{};
  defaults.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_OPENPBR_EXT;
  defaults.pNext = &opaque;
  defaults.baseWeight = 1;
  defaults.specularWeight = 1;
  defaults.specularColor = {1, 1, 1};
  defaults.specularIor = 1.5f;
  defaults.coatColor = {1, 1, 1};
  defaults.coatIor = 1.6f;
  defaults.coatDarkening = 1;
  defaults.fuzzColor = {1, 1, 1};
  defaults.fuzzRoughness = .5f;
  remixapi_MaterialOpenPbrEXT open = defaults;
  remixapi_MaterialInfo material{};
  material.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
  material.pNext = &pbr;
  material.hash = 20;
  remixapi_MaterialHandle mat;
  ok(api.CreateMaterial(&material, &mat));
  remixapi_MeshInfoSurfaceTriangles surface{};
  surface.vertices_values = vertices.data();
  surface.vertices_count = vertices.size();
  surface.indices_values = indices.data();
  surface.indices_count = indices.size();
  surface.material = mat;
  remixapi_MeshInfo mesh{};
  mesh.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
  mesh.hash = 30;
  mesh.surfaces_values = &surface;
  mesh.surfaces_count = 1;
  remixapi_MeshHandle geometry;
  ok(api.CreateMesh(&mesh, &geometry));
  remixapi_InstanceInfo instance{};
  instance.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
  instance.mesh = geometry;
  instance.doubleSided = 1;
  for (int i = 0; i < 3; ++i)
    instance.transform.matrix[i][i] = 1;
  auto frame = remix::test::preparedFrame([&] {
    ok(api.PumpEvents());
    ok(api.SetupCamera(&camera));
    ok(api.DrawLightInstance(sun));
    ok(api.DrawInstance(&instance));
    ok(api.Present(nullptr));
  });
  // The mean linear colour of the dome's centre (seen head-on) and of its
  // rim (seen at grazing angles).
  struct Result {
    std::array<double, 3> centre{}, rim{};
    double peak = 0; // the brightest pixel's green: the sun's highlight
    double stretch = 0; // the highlight's extent along x over its extent along y
  };
  auto capture = [&](const char *name) {
    ok(api.CreateMaterial(&material, &mat));
    for (int i = 0; i < 24; ++i)
      frame();
    const auto file = (directory / (std::string(name) + ".png")).string();
    std::filesystem::file_time_type previous;
    ok(remix::test::requestScreenshot(api, file.c_str(), frame, &previous));
    frame();
    frame();
    int w, h, c;
    ok(remix::test::waitForScreenshot(api, file.c_str(), previous));
    auto *bytes = stbi_load(file.c_str(), &w, &h, &c, 4);
    require(bytes, "Missing OpenPBR screenshot");
    Result result;
    int counts[2] = {};
    for (int y = 0; y < h; ++y)
      for (int x = 0; x < w; ++x) {
        const double u = 2. * (x + .5) / w - 1, v = 2. * (y + .5) / h - 1;
        const double r = std::sqrt(u * u + v * v);
        result.peak = std::max(result.peak, std::pow(bytes[(y * w + x) * 4 + 1] / 255., 2.2));
        const int region = r < .3 ? 0 : r > .8 && r < .95 ? 1 : -1;
        if (region < 0)
          continue;
        ++counts[region];
        for (int channel = 0; channel < 3; ++channel)
          (region ? result.rim : result.centre)[channel] += std::pow(bytes[(y * w + x) * 4 + channel] / 255., 2.2);
      }
    // The highlight: the columns and the rows with several pixels above
    // half the peak (a stray bright sample is not the highlight).
    std::vector<int> columns(w), rows(h);
    for (int y = 0; y < h; ++y)
      for (int x = 0; x < w; ++x)
        if (std::pow(bytes[(y * w + x) * 4 + 1] / 255., 2.2) > .5 * result.peak) {
          ++columns[x];
          ++rows[y];
        }
    const auto wide = [](const std::vector<int> &counts) {
      return double(std::count_if(counts.begin(), counts.end(), [](int count) { return count >= 4; }));
    };
    result.stretch = (wide(columns) / w) / std::max(wide(rows) / h, 1. / h);
    stbi_image_free(bytes);
    for (int channel = 0; channel < 3; ++channel) {
      result.centre[channel] /= std::max(counts[0], 1);
      result.rim[channel] /= std::max(counts[1], 1);
    }
    std::printf("%-18s centre %.4f %.4f %.4f  rim %.4f %.4f %.4f  peak %.3f  stretch %.2f\n", name, result.centre[0], result.centre[1],
                result.centre[2], result.rim[0], result.rim[1], result.rim[2], result.peak, result.stretch);
    std::fflush(stdout);
    return result;
  };
  auto close = [](const std::array<double, 3> &a, const std::array<double, 3> &b, double tolerance) {
    for (int c = 0; c < 3; ++c)
      if (std::abs(a[c] - b[c]) > tolerance * std::max({a[c], b[c], .05}))
        return false;
    return true;
  };
  const auto plain = capture("plain");
  // OpenPBR's defaults are the surface every PBR material is, but for the
  // diffuse lobe's roughness, which without it is the specular one's.
  material.pNext = &open;
  open.baseDiffuseRoughness = .5f;
  const auto same = capture("defaults");
  expect(close(plain.centre, same.centre, .04) && close(plain.rim, same.rim, .06),
          "OpenPBR's defaults changed a PBR surface");
  open = defaults;
  const auto base = capture("base");
  // base_weight scales the base's colour.
  open.baseWeight = .5f;
  const auto half = capture("base-weight");
  expect(half.centre[1] < .7 * base.centre[1] && half.centre[1] > .3 * base.centre[1],
          "base_weight does not scale the diffuse reflection");
  open = defaults;
  // specular_weight 0: no highlight of the sun.
  open.specularWeight = 0;
  const auto matte = capture("no-specular");
  expect(matte.centre[0] < base.centre[0] * .98, "specular_weight 0 kept the reflection");
  open = defaults;
  // A coat: a smooth one adds a sharp highlight of the sun to a rough base;
  // a red one tints what is under it.
  opaque.albedoConstant = {.05f, .05f, .05f};
  const auto undercoat = capture("coat-base");
  open.coatWeight = 1;
  open.coatRoughness = .05f;
  const auto coated = capture("coat");
  expect(undercoat.peak < .5 && coated.peak > .9, "A smooth coat adds no sharp highlight to a rough base");
  opaque.albedoConstant = {.6f, .6f, .6f};
  const auto clear = capture("coat-clear");
  open.coatColor = {1, .2f, .2f};
  const auto red = capture("coat-red");
  expect(red.centre[1] < .6 * clear.centre[1] && red.centre[0] > .7 * clear.centre[0],
          "coat_color does not tint the base");
  open.coatColor = {1, 1, 1};
  open.coatDarkening = 0;
  const auto undarkened = capture("coat-no-darkening");
  expect(undarkened.centre[1] > clear.centre[1] * 1.02, "coat_darkening does not darken the base");
  open = defaults;
  // Fuzz: a blue rim on a dark base, and little head-on.
  opaque.albedoConstant = {.05f, .05f, .05f};
  const auto dark = capture("dark");
  open.fuzzWeight = 1;
  open.fuzzColor = {.2f, .3f, 1};
  open.fuzzRoughness = .5f;
  const auto fuzzy = capture("fuzz");
  expect(fuzzy.rim[2] > dark.rim[2] + .01 && fuzzy.rim[2] - dark.rim[2] > 2 * (fuzzy.centre[2] - dark.centre[2]) &&
              fuzzy.rim[2] - dark.rim[2] > 2 * (fuzzy.rim[0] - dark.rim[0]),
          "Fuzz is not a tinted sheen at grazing angles");
  // The weight map: the coat's weight by its red, the fuzz's by its green.
  {
    auto texture = [&](uint64_t id, std::array<uint8_t, 4> pixel) {
      remixapi_TextureInfo info{};
      info.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_INFO;
      info.hash = id;
      info.width = info.height = info.depth = info.mipLevels = 1;
      info.format = REMIXAPI_FORMAT_R8G8B8A8_SRGB;
      info.data = pixel.data();
      info.dataSize = 4;
      remixapi_TextureHandle handle;
      ok(api.CreateTexture(&info, &handle));
    };
    texture(0xa, {255, 0, 0, 255});
    texture(0xb, {0, 255, 0, 255});
    const std::filesystem::path coatOnly("0xa"), fuzzOnly("0xb");
    open.weightTexture = coatOnly.c_str();
    const auto fuzzMasked = capture("fuzz-masked");
    open.weightTexture = fuzzOnly.c_str();
    const auto fuzzKept = capture("fuzz-kept");
    const double sheen = fuzzy.rim[2] - dark.rim[2];
    expect(fuzzMasked.rim[2] < dark.rim[2] + .25 * sheen && fuzzKept.rim[2] > dark.rim[2] + .75 * sheen,
           "The weight map's green does not scale the fuzz");
    open = defaults;
    open.coatWeight = 1;
    open.coatRoughness = .05f;
    open.weightTexture = fuzzOnly.c_str();
    const auto coatMasked = capture("coat-masked");
    open.weightTexture = coatOnly.c_str();
    const auto coatKept = capture("coat-kept");
    expect(coatMasked.peak < .5 && coatKept.peak > .9, "The weight map's red does not scale the coat");
    expect(close(coatMasked.centre, dark.centre, .1), "A coat masked away still darkens the base");
    // The tint map: its alpha scales the coat's roughness (a rough coat made smooth), its colour the fuzz's.
    texture(0xc, {255, 255, 255, 13});
    texture(0xd, {0, 0, 255, 255});
    texture(0xe, {255, 255, 255, 0});
    const std::filesystem::path smooth("0xc"), blue("0xd"), bare("0xe");
    open.weightTexture = nullptr;
    open.coatRoughness = 1;
    const auto coatRough = capture("coat-rough");
    open.tintTexture = smooth.c_str();
    const auto coatSmoothed = capture("coat-smoothed");
    expect(coatRough.peak < .5 && coatSmoothed.peak > .9, "The tint map's alpha does not scale the coat's roughness");
    open = defaults;
    open.fuzzWeight = 1;
    open.tintTexture = blue.c_str();
    const auto fuzzTinted = capture("fuzz-tinted");
    expect(fuzzTinted.rim[2] > dark.rim[2] + .01 && fuzzTinted.rim[0] < dark.rim[0] + .005,
           "The tint map's colour does not tint the fuzz");
    // The weight map's alpha scales the base's weight.
    open = defaults;
    opaque.albedoConstant = {.6f, .6f, .6f};
    const auto lit = capture("base-lit");
    open.weightTexture = bare.c_str();
    const auto unlit = capture("base-masked");
    expect(unlit.centre[1] < .5 * lit.centre[1], "The weight map's alpha does not scale the base's weight");
    opaque.albedoConstant = {.05f, .05f, .05f};
  }
  // A metal's edge tint: specular_color darkens its rim, not its centre.
  open = defaults;
  opaque.albedoConstant = {.9f, .6f, .2f};
  opaque.metallicConstant = 1;
  opaque.roughnessConstant = .3f;
  const auto metal = capture("metal");
  open.specularColor = {.2f, .2f, .2f};
  const auto tinted = capture("metal-edge-tint");
  expect(close(metal.centre, tinted.centre, .1), "The edge tint changed a metal seen head-on");
  expect(tinted.rim[2] < .95 * metal.rim[2], "specular_color does not tint a metal's rim");
  // specular_roughness_anisotropy: rougher along the tangent (texture U,
  // the dome's x), so the sun's highlight is drawn out along it.
  open.specularColor = {1, 1, 1};
  open.specularRoughnessAnisotropy = .8f;
  const auto brushed = capture("metal-anisotropic");
  expect(brushed.stretch > 1.5 * metal.stretch, "Anisotropy does not draw the highlight out along the tangent");
  // Traced primary rays agree with the rasterized ones.
  opaque.albedoConstant = {.6f, .6f, .6f};
  opaque.metallicConstant = 0;
  opaque.roughnessConstant = .5f;
  open = defaults;
  open.coatWeight = 1;
  open.coatColor = {1, .2f, .2f};
  open.fuzzWeight = .5f;
  const auto raster = capture("layers-raster");
  config("primaryVisibility", "ray");
  const auto ray = capture("layers-ray");
  expect(close(raster.centre, ray.centre, .06) && close(raster.rim, ray.rim, .1),
          "Raster and ray primary surfaces disagree on the layers");
  ok(api.Shutdown());
  if (failures)
    return 1;
  std::puts("OpenPBR base, specular, coat and fuzz passed");
}
