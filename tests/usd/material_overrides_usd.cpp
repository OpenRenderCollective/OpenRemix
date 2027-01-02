#include "usd/loader.h"
#include "usd/material_overrides_usd.h"

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace {
  namespace fs = std::filesystem;

  int g_failures = 0;
  void check(bool cond, const char *msg) {
    if (!cond) {
      std::fprintf(stderr, "FAIL: %s\n", msg);
      ++g_failures;
    }
  }
  bool approx(float a, float b, float eps = 1e-4f) { return std::abs(a - b) <= eps; }

  std::string readAll(const fs::path &p) {
    std::ifstream in(p);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
  }
} // namespace

int main() {
  const fs::path dir = fs::temp_directory_path() / "openremix_material_overrides_usd_test";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);

  const fs::path modPath = dir / "mod.usda";
  std::string err;
  check(remix::usd::createEmptyModFile(modPath, 0.01, 2, &err), "createEmptyModFile succeeds");
  check(fs::exists(modPath), "mod.usda exists");

  const std::string emptyText = readAll(modPath);
  check(emptyText.find("#usda 1.0") != std::string::npos, "mod.usda has #usda 1.0 header");
  check(emptyText.find("lightspeed_layer_type = \"replacement\"") != std::string::npos,
        "mod.usda has RTX Remix replacement layer metadata");

  // Save an opaque PBR override and a translucent glass override.
  remix::scene::MaterialOverrideMap overrides;
  constexpr uint64_t kOpaqueHash = 0x1122334455667788ull;
  constexpr uint64_t kGlassHash = 0xAABBCCDDEEFF0011ull;

  auto &op = overrides[kOpaqueHash];
  op.albedoTint[0] = 0.8f;
  op.albedoTint[1] = 0.6f;
  op.albedoTint[2] = 0.4f;
  op.albedoScale = 1.25f;
  op.overrideLayers = true;
  op.layers.coatWeight = 0.6f;
  op.layers.coatColor[1] = 0.5f;
  op.layers.anisotropy = 0.3f;
  op.layerWeightMap = (dir / "maps" / "weights.png").string();
  op.layerTintMap = "0x1A2B";
  op.albedoBias = 0.05f;
  op.roughnessScale = 0.4f;
  op.roughnessBias = 0.12f;
  op.metallicScale = 0.f;
  op.metallicBias = 0.85f;
  op.normalStrength = 2.25f;
  op.flipNormalY = true;
  op.forcePbr = true;
  op.overrideEmission = true;
  op.emissiveColor[0] = 0.2f;
  op.emissiveColor[1] = 0.8f;
  op.emissiveColor[2] = 1.0f;
  op.emissiveIntensity = 3.5f;
  op.suppressEmissionLight = true;

  auto &gl = overrides[kGlassHash];
  gl.surfaceMode = remix::scene::MaterialOverride::SurfaceMode::Translucent;
  gl.overrideRefractiveIndex = true;
  gl.refractiveIndex = 1.52f;
  gl.overrideTransmittanceColor = true;
  gl.transmittanceColor[0] = 0.9f;
  gl.transmittanceColor[1] = 0.98f;
  gl.transmittanceColor[2] = 0.95f;
  gl.overrideTransmittanceDistance = true;
  gl.transmittanceDistance = 2.5f;
  gl.overrideThinWall = true;
  gl.thinWall = true;
  gl.thinWallThickness = 0.25f;

  check(remix::usd::saveModMaterialOverrides(modPath.string(), overrides, {}, &err),
        "saveModMaterialOverrides succeeds");

  // Verify RTX Remix-compatible USDA output.
  const std::string savedText = readAll(modPath);
  check(savedText.find("mat_1122334455667788") != std::string::npos, "opaque material prim written");
  check(savedText.find("mat_AABBCCDDEEFF0011") != std::string::npos, "glass material prim written");
  check(savedText.find("AperturePBR_Translucent.mdl") != std::string::npos, "RTX Remix Translucent MDL authored");
  check(savedText.find("inputs:diffuse_color_constant") != std::string::npos, "standard diffuse_color_constant written");
  check(savedText.find("inputs:reflection_roughness_constant") != std::string::npos,
        "standard reflection_roughness_constant written");
  check(savedText.find("inputs:metallic_constant") != std::string::npos, "standard metallic_constant written");
  check(savedText.find("inputs:ior_constant") != std::string::npos, "standard ior_constant written");
  check(savedText.find("inputs:transmittance_color") != std::string::npos, "standard transmittance_color written");
  check(savedText.find("inputs:thin_walled") != std::string::npos, "standard thin_walled written");

  // Verify lossless round-trip load.
  remix::scene::MaterialOverrideMap loaded;
  std::set<uint64_t> editorOnly;
  check(remix::usd::loadModMaterialOverrides(modPath.string(), loaded, &editorOnly, &err),
        "loadModMaterialOverrides succeeds");
  check(loaded.size() == 2, "loaded 2 material overrides");
  check(editorOnly.count(kOpaqueHash) == 1 && editorOnly.count(kGlassHash) == 1, "both marked editor-only");

  const auto &lop = loaded.at(kOpaqueHash);
  check(approx(lop.albedoTint[0], 0.8f) && approx(lop.albedoScale, 1.25f) && approx(lop.albedoBias, 0.05f),
        "albedo tint/scale/bias round-trip");
  check(approx(lop.roughnessScale, 0.4f) && approx(lop.roughnessBias, 0.12f), "roughness scale/bias round-trip");
  check(approx(lop.metallicScale, 0.f) && approx(lop.metallicBias, 0.85f), "metallic scale/bias round-trip");
  check(approx(lop.normalStrength, 2.25f) && lop.flipNormalY, "normal strength/flipY round-trip");
  check(lop.overrideEmission && approx(lop.emissiveIntensity, 3.5f) && lop.suppressEmissionLight,
        "emission round-trip");

  check(lop.overrideLayers && approx(lop.layers.coatWeight, 0.6f) && approx(lop.layers.coatColor[1], 0.5f) &&
            approx(lop.layers.anisotropy, 0.3f) && approx(lop.layers.coatIor, 1.6f),
        "OpenPBR layers round-trip");
  check(fs::path(lop.layerWeightMap) == (dir / "maps" / "weights.png").lexically_normal() &&
            lop.layerTintMap == "0x1A2B",
        "OpenPBR layer maps round-trip");
  check(readAll(modPath).find("@./maps/weights.png@") != std::string::npos,
        "a map below the mod is written relative to it");
  const auto &lgl = loaded.at(kGlassHash);
  check(!lgl.overrideLayers, "no layers read where none were written");
  check(lgl.surfaceMode == remix::scene::MaterialOverride::SurfaceMode::Translucent, "glass surfaceMode round-trip");
  check(lgl.overrideRefractiveIndex && approx(lgl.refractiveIndex, 1.52f), "glass IOR round-trip");
  check(lgl.overrideThinWall && lgl.thinWall && approx(lgl.thinWallThickness, 0.25f), "glass thinWall round-trip");

  // Verify OpenRemix's own USD mod loader parses the generated mod.usda cleanly.
  remix::usd::Options opts;
  opts.path = modPath.string();
  opts.meters = 0.01;
  opts.axis = 2;
  opts.preloadTextures = false;
  opts.strictAssets = false;
  const auto snap = remix::usd::load(opts);
  check(snap.scene["replacements"]["materials"].size() == 2, "usd::load finds 2 replacement materials");

  // Verify removal cleans up the editor-only prim cleanly.
  overrides.erase(kOpaqueHash);
  check(remix::usd::saveModMaterialOverrides(modPath.string(), overrides, {kOpaqueHash}, &err),
        "remove override succeeds");
  check(remix::usd::loadModMaterialOverrides(modPath.string(), loaded, &editorOnly, &err),
        "reload after remove succeeds");
  check(loaded.size() == 1 && loaded.count(kGlassHash) == 1, "only glass override remains");
  const std::string afterRemove = readAll(modPath);
  check(afterRemove.find("mat_1122334455667788") == std::string::npos, "removed editor-only prim stripped from mod.usda");

  // A plain constant of a mod is the surface's colour, and stays one when
  // something else is saved.
  {
    std::ofstream(modPath) << R"USD(#usda 1.0
over "RootNode"
{
    over "Looks"
    {
        over "mat_1122334455667788"
        {
            over "Shader"
            {
                color3f inputs:diffuse_color_constant = (0.1, 0, 2.5)
            }
        }
    }
}
)USD";
    check(remix::usd::loadModMaterialOverrides(modPath.string(), loaded, &editorOnly, &err) &&
              loaded.count(kOpaqueHash) == 1,
          "a plain constant is read");
    auto &plain = loaded[kOpaqueHash];
    check(plain.albedoReplaces && approx(plain.albedoScale, 2.5f) && approx(plain.modAlbedo[2], 2.5f),
          "a plain constant is the surface's colour");
    plain.normalStrength = 2.f;
    const auto edited = loaded;
    check(remix::usd::saveModMaterialOverrides(modPath.string(), edited, {}, &err) &&
              remix::usd::loadModMaterialOverrides(modPath.string(), loaded, &editorOnly, &err),
          "a plain constant is saved");
    check(loaded == edited && readAll(modPath).find("openremix:albedo:") == std::string::npos,
          "a plain constant stays one");
    plain.albedoTint[1] = 0.5f;
    const auto colored = loaded;
    check(remix::usd::saveModMaterialOverrides(modPath.string(), colored, {}, &err) &&
              remix::usd::loadModMaterialOverrides(modPath.string(), loaded, &editorOnly, &err),
          "an edited constant is saved");
    check(loaded[kOpaqueHash].albedoReplaces && approx(loaded[kOpaqueHash].albedoTint[1], 0.5f) &&
              loaded[kOpaqueHash].modAlbedo[0] == -1.f,
          "an edited constant still replaces the colour");
  }

  fs::remove_all(dir, ec);
  if (g_failures == 0)
    std::printf("PASS: material_overrides_usd tests\n");
  return g_failures ? 1 : 0;
}
