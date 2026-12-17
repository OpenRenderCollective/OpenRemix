#include "scene/fixtures.h"
#include "scene/material_overrides.h"
#include "scene/temporal.h"

#include <cmath>
#include <filesystem>

using namespace remix::test;
using remix::scene::MaterialOverride;
using remix::scene::MaterialOverrideMap;

namespace {
  bool approx(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }
} // namespace

int main() {
  remix::NativeResources resources;

  // Create two textures and materials (one opaque, one translucent/front).
  const auto pathA = std::filesystem::path("0x101");
  const auto pathB = std::filesystem::path("0x202");
  uint8_t pixelA[] = {200, 120, 80, 255};
  uint8_t pixelB[] = {100, 180, 220, 255};

  auto uploadTex = [&](uint64_t hash, const uint8_t *px) {
    remixapi_TextureInfo tex{};
    tex.hash = hash;
    tex.format = REMIXAPI_FORMAT_R8G8B8A8_SRGB;
    tex.width = tex.height = tex.depth = tex.mipLevels = 1;
    tex.data = px;
    tex.dataSize = 4;
    remixapi_TextureHandle th{};
    resources.createTexture(tex, th);
  };
  uploadTex(0x101, pixelA);
  uploadTex(0x202, pixelB);

  remixapi_MaterialInfoOpaqueEXT opaque{};
  opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
  opaque.albedoConstant = {1, 1, 1};
  opaque.opacityConstant = 1;
  opaque.alphaTestType = 7;
  opaque.roughnessConstant = 1.f;
  opaque.metallicConstant = 0.f;

  remixapi_MaterialInfoPbrEXT noPbr{};
  noPbr.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_PBR_EXT;
  noPbr.enabled = 0;
  opaque.pNext = &noPbr;

  remixapi_MaterialInfo infoA{};
  infoA.hash = 0x1001;
  infoA.pNext = &opaque;
  infoA.albedoTexture = pathA.c_str();
  infoA.normalTexture = pathA.c_str();
  remixapi_MaterialHandle matA{};
  resources.createMaterial(infoA, matA);

  remixapi_MaterialInfo infoB{};
  infoB.hash = 0x2002;
  infoB.pNext = &opaque;
  infoB.albedoTexture = pathB.c_str();
  remixapi_MaterialHandle matB{};
  resources.createMaterial(infoB, matB);

  // Check findMaterialForTexture
  size_t matchCount = 0;
  auto foundA = resources.findMaterialForTexture(0x101, &matchCount);
  require(foundA != nullptr && matchCount == 1, "findMaterialForTexture failed for 0x101");

  auto meshA = quad(resources, 0x301, matA);
  auto meshB = quad(resources, 0x302, matB);

  auto instA = instance(meshA);
  instA.transform.matrix[2][3] = -5.5f; // quad vertices sit at local z=+0.5 -> world z=-5.0
  auto instB = instance(meshB);
  instB.transform.matrix[2][3] = -2.5f; // quad vertices sit at local z=+0.5 -> world z=-2.0

  resources.drawInstance(instA);
  resources.drawInstance(instB);
  const auto origMatA = resources.draws()[0].material;
  const auto origMatB = resources.draws()[1].material;
  const auto origSigA = remix::scene::TemporalHistory::materialSignature(resources.draws()[0]);
  require(!origMatA->pbr && approx(origMatA->normalStrength, 1.f), "default material fields incorrect");
  resources.finishFrame();

  // 1. Apply PBR override (albedo scale+bias+tint, roughness/metallic scale+bias, normal strength, flip Y, emission, SSS, iridescence)
  MaterialOverride ovA{};
  ovA.albedoTint[0] = 0.8f;
  ovA.albedoTint[1] = 0.9f;
  ovA.albedoTint[2] = 0.7f;
  ovA.albedoScale = 1.5f;
  ovA.albedoBias = 0.1f;
  ovA.roughnessScale = 0.4f;
  ovA.roughnessBias = -0.05f;
  ovA.metallicScale = 0.f;
  ovA.metallicBias = 0.85f;
  ovA.normalStrength = 2.25f;
  ovA.flipNormalY = true;
  ovA.overrideEmission = true;
  ovA.emissiveColor[0] = 1.f;
  ovA.emissiveColor[1] = 0.5f;
  ovA.emissiveColor[2] = 0.25f;
  ovA.emissiveIntensity = 4.f;
  ovA.overrideLayers = true;
  ovA.layers.coatWeight = 0.75f;
  ovA.layers.coatIor = 9.f; // clamped to the layers' range
  ovA.layers.fuzzColor[2] = 0.25f;
  ovA.layerWeightMap = "0x202"; // a texture the game uploaded
  ovA.layerTintMap = "no-such-file.png"; // unreadable: the material keeps none
  ovA.overrideIridescence = true;
  ovA.iridescenceStrength = 0.6f;
  ovA.iridescenceThickness = 350.f;
  ovA.overrideSubsurface = true;
  ovA.sssWeight = 0.3f;

  MaterialOverrideMap overrides;
  overrides[0x101] = ovA;
  resources.syncMaterialOverrides(overrides);

  resources.drawInstance(instA);
  resources.drawInstance(instB);
  const auto &drawA = resources.draws()[0];
  const auto &drawB = resources.draws()[1];
  require(drawA.material != origMatA, "override did not produce new material");
  require(drawB.material == origMatB, "unmodified texture material changed");
  require(drawA.material->pbr, "override should auto-enable PBR");
  require(approx(drawA.material->tint[0], 1.2f) && approx(drawA.material->albedoBias[0], 0.1f),
          "albedo scale/bias mismatch");
  require(approx(drawA.material->roughnessScale, 0.4f) && approx(drawA.material->roughnessBias, -0.05f),
          "roughness scale/bias mismatch");
  require(approx(drawA.material->metallicScale, 0.f) && approx(drawA.material->metallicBias, 0.85f),
          "metallic scale/bias mismatch");
  require(approx(drawA.material->normalStrength, 2.25f) && drawA.material->normalEncoding == 3,
          "normal strength or Y flip mismatch");
  require(approx(drawA.material->emission[0], 4.f) && approx(drawA.material->emission[1], 2.f),
          "emission override mismatch");
  require(approx(drawA.material->iridescence.strength, 0.6f) && approx(drawA.material->subsurface.weight, 0.3f),
          "iridescence / SSS override mismatch");
  const auto &layersA = drawA.material->openPbr;
  require(layersA.enabled && drawA.material->pbr && approx(layersA.coatWeight, 0.75f) && layersA.coatIor == 3.f &&
              approx(layersA.fuzzColor[2], 0.25f) && layersA.baseWeight == 1.f,
          "OpenPBR layers override mismatch");
  require(layersA.weightTexture && layersA.weightTexture->getHash() == 0x202 && !layersA.weightTexture->pixels.srgb &&
              !layersA.tintTexture,
          "OpenPBR layer maps override mismatch");
  require(remix::scene::TemporalHistory::materialSignature(drawA) != origSigA,
          "temporal material signature must reflect PBR override");
  resources.finishFrame();

  // 2. Convert texture B to translucent thin glass sheet
  MaterialOverride ovB{};
  ovB.surfaceMode = MaterialOverride::SurfaceMode::Translucent;
  ovB.overrideRefractiveIndex = true;
  ovB.refractiveIndex = 1.52f;
  ovB.overrideTransmittanceColor = true;
  ovB.transmittanceColor[0] = 0.8f;
  ovB.transmittanceColor[1] = 0.95f;
  ovB.transmittanceColor[2] = 0.9f;
  ovB.overrideTransmittanceDistance = true;
  ovB.transmittanceDistance = 2.f;
  ovB.overrideThinWall = true;
  ovB.thinWall = true;
  ovB.thinWallThickness = 0.5f;
  overrides[0x202] = ovB;
  resources.syncMaterialOverrides(overrides);

  resources.drawInstance(instA);
  resources.drawInstance(instB);
  const auto &glassDraw = resources.draws()[1];
  require(glassDraw.material->transmission && glassDraw.material->translucent && glassDraw.blend.enabled,
          "translucent override did not enable transmission/blending");
  require(approx(glassDraw.material->refractiveIndex, 1.52f) && approx(glassDraw.material->thinWallThickness, 0.5f),
          "translucent optical parameters mismatch");

  // 3. CPU raycast viewport picking (front glass quad B at z=-2, back opaque quad A at z=-5)
  remixapi_CameraInfoParameterizedEXT camParam{};
  camParam.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO_PARAMETERIZED_EXT;
  camParam.position = {0.f, 0.f, 0.f};
  camParam.forward = {0.f, 0.f, -1.f};
  camParam.up = {0.f, 1.f, 0.f};
  camParam.right = {1.f, 0.f, 0.f};
  camParam.fovYInDegrees = 60.f;
  camParam.aspect = 1.f;
  camParam.nearPlane = 0.1f;
  camParam.farPlane = 100.f;
  remixapi_CameraInfo cam{};
  cam.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO;
  cam.pNext = &camParam;
  cam.type = REMIXAPI_CAMERA_TYPE_WORLD;
  resources.setupCamera(cam);

  const auto hits = resources.pickSurfacesAt(0.f, 0.f);
  require(hits.size() == 2, "expected 2 overlapping surface hits at screen center");
  require(hits[0].textureHash == 0x202 && hits[0].translucent && approx(hits[0].position[2], -2.f, 0.05f) &&
              approx(hits[0].distance, 1.9f, 0.05f),
          "nearest pick hit should be front glass quad 0x202");
  require(hits[1].textureHash == 0x101 && !hits[1].translucent && approx(hits[1].position[2], -5.f, 0.05f) &&
              approx(hits[1].distance, 4.9f, 0.05f),
          "second pick hit should be back quad 0x101");

  // Hidden texture should be skipped by picking
  resources.setTextureHidden(0x202, true);
  const auto hitsAfterHide = resources.pickSurfacesAt(0.f, 0.f);
  require(hitsAfterHide.size() == 1 && hitsAfterHide[0].textureHash == 0x101,
          "hidden texture must be skipped by viewport picker");
  resources.clearHiddenTextures();
  resources.finishFrame();

  // Displacement depths: applied to a material with a height map (clamped to
  // RTX Remix's 0..65504), ignored on one without.
  {
    auto displaced = std::make_shared<remix::scene::Material>();
    displaced->heightTexture = std::make_shared<remix::scene::Texture>();
    displaced->displaceIn = 0.05f;
    MaterialOverride depth;
    depth.overrideDisplacement = true;
    depth.displaceIn = 0.2f;
    depth.displaceOut = -1.f;
    const auto result = remix::scene::applyMaterialOverride(displaced, depth);
    require(approx(result->displaceIn, 0.2f) && result->displaceOut == 0.f && approx(displaced->displaceIn, 0.05f),
            "displacement override must set clamped depths on a copy");
    auto flat = std::make_shared<remix::scene::Material>();
    require(remix::scene::applyMaterialOverride(flat, depth)->displaceIn == 0.f,
            "displacement override must leave a material without a height map flat");
  }

  return 0;
}
