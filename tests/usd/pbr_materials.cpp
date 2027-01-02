#include "forward/material.h"
#include "forward/bake/data.h"
#include "scene/bake_material.h"
#include "scene/fixtures.h"
#include "usd/loader.h"
#include "usd/material_overrides_usd.h"
#include "usd/mods.h"
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <thread>
#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

namespace {
  using namespace remix;
  using namespace remix::test;
  void image(const std::filesystem::path &path, std::array<uint8_t, 4> pixel) {
    // One linear RGBA texel in an ordinary DDS, like generated PBR assets.
    uint32_t header[32]{};
    header[0] = 0x20534444;
    header[1] = 124;
    header[2] = 0x100f;
    header[3] = header[4] = 1;
    header[5] = 4;
    header[7] = 1;
    header[19] = 32;
    header[20] = 0x41;
    header[22] = 32;
    header[23] = 0xff;
    header[24] = 0xff00;
    header[25] = 0xff0000;
    header[26] = 0xff000000;
    header[27] = 0x1000;
    std::ofstream file(path, std::ios::binary);
    file.write(reinterpret_cast<const char *>(header), sizeof(header));
    file.write(reinterpret_cast<const char *>(pixel.data()), pixel.size());
  }
  template <typename Ready> void settle(NativeResources &resources, uint64_t instance, Ready ready) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    do {
      resources.finishFrame();
      usd::modBoundary(resources);
      resources.drawRetained(nullptr);
      if (ready(*resources.retained(instance)->records.front().material))
        return;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while (std::chrono::steady_clock::now() < deadline);
    throw std::runtime_error(std::string("PBR material did not publish: ") + usd::modDiagnostic());
  }
} // namespace
void overriddenTintTests() {
  using namespace remix;
  using namespace remix::test;
  const auto directory =
      std::filesystem::temp_directory_path() / ("openremix-usd-tint-" + std::to_string(getpid()));
  std::filesystem::remove_all(directory);
  std::filesystem::create_directories(directory / "a");
  const auto albedo = directory / "original.dds";
  image(albedo, {200, 100, 50, 255});
  // Each names its shader's file. The first authors no colour.
  std::ofstream(directory / "a/mod.usda") << R"USD(#usda 1.0
(metersPerUnit = 0.01; upAxis = "Z")
over "RootNode" {
over "Looks" {
over "mat_00000000000000A1" {
over "Shader" {
 uniform asset info:mdl:sourceAsset = @AperturePBR_Opaque.mdl@
 float inputs:reflection_roughness_constant = 0.25
}
}
over "mat_00000000000000A2" {
over "Shader" {
 uniform asset info:mdl:sourceAsset = @AperturePBR_Opaque.mdl@
 float inputs:reflection_roughness_constant = 0.25
 color3f inputs:diffuse_color_constant = (0.1, 0.2, 0.5)
}
}
over "mat_00000000000000A3" {
over "Shader" {
 uniform asset info:mdl:sourceAsset = @AperturePBR_Translucent.mdl@
 float inputs:reflection_roughness_constant = 0.25
 color3f inputs:transmittance_color = (0.3, 0.65, 0.86)
}
}
}
}
)USD";
  {
    NativeResources resources;
    struct Stop {
      NativeResources &resources;
      ~Stop() { usd::stopMods(resources); }
    } stop{resources};
    require(usd::configureMods(directory.string().c_str(), .01, 2, false) == REMIXAPI_ERROR_CODE_SUCCESS,
            "Overrides with and without a colour configure");
    uint64_t name = 0x8800;
    const auto tint = [&](uint64_t source, bool textured) {
      const auto original = material(resources, ++name, .8f, .6f, .4f, 1, textured ? albedo.c_str() : nullptr);
      resources.setMaterialSourceHash(original, source);
      const auto handle = resources.createRetained(instance(quad(resources, ++name, original)));
      settle(resources, handle, [](const auto &m) { return m.roughness == .25f || m.transmission; });
      const auto &m = *resources.retained(handle)->records.front().material;
      return std::array{m.tint[0], m.tint[1], m.tint[2]};
    };
    require(tint(0xA1, true) == std::array{.8f, .6f, .4f},
            "An override that authors no colour keeps the game's over the game's texture");
    require(tint(0xA1, false) == std::array{.7f, .7f, .7f}, "Without a texture the colour is the mod's");
    require(tint(0xA2, false) == std::array{.1f, .2f, .5f}, "An authored colour is applied once");
    require(tint(0xA2, true) == std::array{.8f, .6f, .4f}, "An authored colour does nothing over a texture");
    require(tint(0xA3, true) == std::array{.3f, .65f, .86f}, "Glass takes the mod's transmittance");

    // The live material editor shows the mod's colour and changes it.
    const auto close = [](const std::array<float, 3> &a, const std::array<float, 3> &b) {
      return std::abs(a[0] - b[0]) < 1e-5f && std::abs(a[1] - b[1]) < 1e-5f && std::abs(a[2] - b[2]) < 1e-5f;
    };
    const auto mod = usd::modStatus().mods.at(0).name;
    auto draft = usd::modMaterialOverrides(mod);
    auto &edit = draft.at(0xA2);
    require(edit.albedoTint[0] == .1f && edit.albedoTint[1] == .2f && edit.albedoTint[2] == .5f &&
                edit.albedoScale == 1.f,
            "The editor shows the mod's colour");
    edit.normalStrength = 2.f;
    usd::setMaterialEditorPreview(mod, draft, true);
    resources.finishFrame();
    usd::modBoundary(resources);
    require(tint(0xA2, false) == std::array{.1f, .2f, .5f} && tint(0xA2, true) == std::array{.8f, .6f, .4f},
            "Editing something else leaves the colour");
    edit.albedoTint[0] = .5f;
    edit.albedoTint[2] = .25f;
    usd::setMaterialEditorPreview(mod, draft, true);
    resources.finishFrame();
    usd::modBoundary(resources);
    require(close(tint(0xA2, false), {.5f, .2f, .25f}), "A colour edited live is applied once");
    require(close(tint(0xA2, true), {.4f, .12f, .1f}), "A colour edited live tints a texture once");
    // Saved, both look as they did in the editor.
    require(usd::saveModMaterialOverrides(mod, draft).empty(), "The edited colour is saved");
    scene::MaterialOverrideMap saved;
    require(usd::loadModMaterialOverrides((directory / "a/mod.usda").string(), saved), "The saved mod is read");
    usd::setMaterialEditorPreview(mod, saved, true);
    resources.finishFrame();
    usd::modBoundary(resources);
    require(close(tint(0xA2, false), {.5f, .2f, .25f}) && close(tint(0xA2, true), {.4f, .12f, .1f}),
            "A saved colour looks as it did in the editor");
  }
  std::filesystem::remove_all(directory);
}
void pbrMaterialTests() {
  using namespace remix;
  using namespace remix::test;
  const auto temporary = std::filesystem::weakly_canonical(std::filesystem::temp_directory_path());
  const auto directory = temporary / ("openremix-usd-pbr-" + std::to_string(getpid()));
  require(std::filesystem::create_directory(directory), "PBR fixture owns a fresh temporary directory");
  struct Cleanup {
    std::filesystem::path directory, parent;
    ~Cleanup() {
      // Only this freshly created direct child of the temporary folder belongs
      // to the test. Refuse recursive cleanup if that ownership has changed.
      std::error_code error;
      const auto resolved = std::filesystem::weakly_canonical(directory, error);
      if (!error && resolved.parent_path() == parent)
        std::filesystem::remove_all(directory, error);
    }
  } cleanup{directory, temporary};
  std::filesystem::create_directories(directory / "generated");
  const auto albedo = directory / "original.dds", normal = directory / "generated/normal.dds",
             roughness = directory / "generated/roughness.dds";
  image(albedo, {200, 100, 50, 255});
  image(normal, {128, 128, 255, 255});
  image(roughness, {64, 64, 64, 255});
  std::ofstream(directory / "generated/mod.usda") << R"USD(#usda 1.0
(metersPerUnit = 0.01; upAxis = "Z")
over "RootNode" {
over "Looks" {
over "mat_F112ECDA59AB324E" {
over "Shader" {
 uniform asset info:mdl:sourceAsset = @AperturePBR_Opaque.mdl@
 int inputs:encoding = 0
 asset inputs:normalmap_texture = @./normal.dds@ (colorSpace = "raw")
 asset inputs:reflectionroughness_texture = @./roughness.dds@ (colorSpace = "raw")
 float inputs:metallic_constant = 0.7
 asset inputs:height_texture = @./roughness.dds@ (colorSpace = "raw")
 float inputs:displace_in = 0.1
 float inputs:displace_out = 0.02
}
}
over "mat_A1E8B08914979321" {
over "Shader" {
 uniform asset info:mdl:sourceAsset = @AperturePBR_Translucent.mdl@
 float inputs:ior_constant = 1.33
 color3f inputs:transmittance_color = (0.3, 0.65, 0.86)
 float inputs:transmittance_measurement_distance = 800
 bool inputs:thin_walled = 0
}
}
over "mat_A1E8B08914979322" {
over "Shader" {
 uniform asset info:mdl:sourceAsset = @AperturePBR_Translucent.mdl@
 color3f inputs:transmittance_color = (0.8, 0.9, 1)
 bool inputs:thin_walled = 1
 float inputs:thin_wall_thickness = 0.1
}
}
over "mat_A1E8B08914979323" {
over "Shader" {
 uniform asset info:mdl:sourceAsset = @AperturePBR_Translucent.mdl@
 asset inputs:transmittance_texture = @../original.dds@
 float inputs:ior_constant = 1.4
 color3f inputs:transmittance_color = (0.2, 0.4, 0.6)
 float inputs:transmittance_measurement_distance = 100
}
}
}
}
)USD";
  const auto deferred = usd::load({(directory / "generated/mod.usda").string(), .01, 2, true});
  require(deferred.textures.empty(), "Unused material-only replacements stay lazy");
  NativeResources resources;
  struct Stop {
    NativeResources &resources;
    ~Stop() { usd::stopMods(resources); }
  } stop{resources};
  const auto original = material(resources, 0x7788, .8f, .6f, .4f, 1, albedo.c_str(), 5);
  resources.setMaterialSourceHash(original, 0xF112ECDA59AB324Eull);
  const auto handle = resources.createRetained(instance(quad(resources, 0x7789, original)));
  const auto originalMaterial = resources.retained(handle)->records.front().material;
  const remixapi_BakeSceneInfoEXT request{
      sizeof(request), REMIXAPI_BAKE_SCENE_VERSION_EXT, 7, 1, 1, REMIXAPI_BAKE_SCENE_READY_EXT, 1, 0, &handle,
      nullptr};
  resources.setBakeScene(&request);
  const auto before = resources.bakeScene();
  require(usd::configureMods(directory.string().c_str(), .01, 2, false) == REMIXAPI_ERROR_CODE_SUCCESS,
          "Generated PBR replacement directory configures");
  settle(resources, handle, [](const auto &m) { return m.normalTexture && m.roughnessTexture && m.heightTexture; });
  const auto replaced = resources.retained(handle)->records.front();
  const auto &m = *replaced.material;
  require(m.texture == originalMaterial->texture && std::equal(m.tint, m.tint + 4, originalMaterial->tint) &&
              m.compare == originalMaterial->compare && m.reference == originalMaterial->reference,
          "A generated normal/roughness replacement preserves source albedo, "
          "tint and alpha state");
  require(!m.normalTexture->pixels.srgb && !m.roughnessTexture->pixels.srgb && m.normalEncoding == 1,
          "Generated raw PBR textures and MDL normal encoding reach the shared "
          "scene correctly");
  require(!m.heightTexture->pixels.srgb && m.displaceIn == .1f && m.displaceOut == .02f &&
              scene::displacedMaterial(m),
          "A generated height map and its depths reach the shared scene (displacement)");
  const auto shading = forward::materialData(replaced);
  require((shading.maps[0] & 5) == 5 && shading.maps[1] == 1 && shading.pbr[1] == .7f,
          "Forward+ consumes the resolved normal, roughness and metallic "
          "properties");
  resources.setBakeScene(&request);
  const auto baked = resources.bakeScene();
  require(baked->contentHash != before->contentHash &&
              baked->draws.front().material->normalTexture == m.normalTexture &&
              baked->draws.front().material->roughnessTexture == m.roughnessTexture,
          "The frozen baker receives the same PBR texture assets as the live "
          "shared scene");
  require(!before->draws.front().material->normalTexture,
          "Publishing a replacement cannot mutate an existing bake snapshot");
  image(roughness, {192, 192, 192, 255});
  usd::reloadMods();
  settle(resources, handle, [](const auto &value) {
    return value.roughnessTexture && value.roughnessTexture->pixels.mips.front()[0] == 192;
  });
  resources.setBakeScene(&request);
  require(resources.bakeScene()->contentHash != baked->contentHash &&
              baked->draws.front().material->roughnessTexture->pixels.mips.front()[0] == 64,
          "Same-path texture edits invalidate new bakes while keeping the "
          "published snapshot immutable");
  usd::stopMods(resources);
  resources.finishFrame();
  resources.drawRetained(nullptr);
  require(resources.retained(handle)->records.front().material == originalMaterial,
          "Disabling the shared mod restores the source material");
  // A generated water override has no albedo of its own, just as the opaque
  // normal/roughness override above. Its RGB is an optical coefficient and must
  // survive the merge with the source texture and alpha state.
  remixapi_MaterialInfoTranslucentEXT glass{};
  glass.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
  glass.refractiveIndex = 1.5f;
  glass.transmittanceColor = {.9f, .9f, .9f};
  glass.transmittanceMeasurementDistance = 50;
  remixapi_MaterialBakeBoundaryEXT boundary{};
  boundary.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_BAKE_BOUNDARY_EXT;
  boundary.smoothBoundary = 1;
  glass.pNext = &boundary;
  remixapi_MaterialInfo water{};
  water.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
  water.pNext = &glass;
  water.hash = 0x7790;
  water.albedoTexture = albedo.c_str();
  remixapi_MaterialHandle waterMaterial;
  resources.createMaterial(water, waterMaterial);
  resources.setMaterialSourceHash(waterMaterial, 0xA1E8B08914979321ull);
  const auto waterHandle = resources.createRetained(instance(quad(resources, 0x7791, waterMaterial)));
  const auto waterSource = resources.retained(waterHandle)->records.front().material;
  require(waterSource->bakeSmoothBoundary, "The water fixture supplies an authored volume boundary");
  require(usd::configureMods(directory.string().c_str(), .01, 2, false) == REMIXAPI_ERROR_CODE_SUCCESS,
          "Generated transmission materials configure");
  settle(resources, waterHandle, [](const auto &value) { return value.refractiveIndex == 1.33f; });
  const auto volume = resources.retained(waterHandle)->records.front().material;
  require(volume->transmittanceDistance == 800 && volume->tint[0] == .3f && volume->tint[1] == .65f &&
              volume->tint[2] == .86f,
          "A generated volume retains its authored absorption distance and transmittance color");
  require(volume->texture == waterSource->texture && volume->bakeSmoothBoundary &&
              scene::validSmoothBoundary(*volume),
          "A valid water override keeps the source texture and authored bake boundary");
  auto waterRequest = request;
  waterRequest.instances = &waterHandle;
  resources.setBakeScene(&waterRequest);
  const auto waterBake = resources.bakeScene();
  require(waterBake && waterBake->draws.size() == 1 &&
              waterBake->draws.front().material->bakeSmoothBoundary &&
              waterBake->draws.front().material->transmittanceDistance == 800 &&
              waterBake->draws.front().material->tint[0] == .3f,
          "Frozen transport receives the same authored water absorption as the live resolved scene");
  const auto packed = forward::bake::pack(*waterBake);
  const auto &optics = packed.materials.front().optics;
  require((packed.materials.front().flags[3] & forward::bake::dielectricBoundaryFlag) && optics[3] == 1.33f,
          "The GPU transport input classifies the replacement as a refracting boundary");
  for (uint32_t channel = 0; channel < 3; ++channel)
    require(std::abs(std::exp(-optics[channel] * 800) - volume->tint[channel]) < 1e-6f,
            "GPU extinction reproduces authored transmission at the material's measured distance");
  resources.setMaterialSourceHash(waterMaterial, 0xA1E8B08914979323ull);
  settle(resources, waterHandle, [](const auto &value) { return value.refractiveIndex == 1.4f; });
  const auto textured = resources.retained(waterHandle)->records.front().material;
  require(textured->bakeSmoothBoundary && textured->transmittanceDistance == 100 && textured->tint[0] == .2f,
          "A volume with an explicit replacement texture also preserves the source's boundary policy");
  resources.setMaterialSourceHash(waterMaterial, 0xA1E8B08914979322ull);
  settle(resources, waterHandle, [](const auto &value) { return value.tint[0] == .8f; });
  const auto sheet = resources.retained(waterHandle)->records.front().material;
  require(sheet->transmission && sheet->transmittanceDistance == 0 && !sheet->bakeSmoothBoundary,
          "A thin-walled override cannot inherit the source's homogeneous volume boundary");
  require(volume->transmittanceDistance == 800 && volume->bakeSmoothBoundary &&
              waterBake->draws.front().material->transmittanceDistance == 800,
          "Changing volume classification leaves an already resolved material immutable");
  std::puts("Generated PBR: lazy USD loading, albedo preservation, Forward+ "
            "inputs and immutable bake reload "
            "passed");
}
