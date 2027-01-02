#pragma once
#include "scene/types.h"
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>

namespace remix::scene {

  // Per-texture live PBR material override, edited in the Textures tab and
  // applied on top of resolved materials (both original and USD mod materials).
  struct MaterialOverride {
    enum class SurfaceMode : uint8_t { Keep = 0, Opaque = 1, Translucent = 2 };

    bool enabled = true;

    // Albedo adjustments (opaque / non-transmissive surfaces)
    float albedoTint[3] = {1.f, 1.f, 1.f};
    float albedoScale = 1.f;
    float albedoBias = 0.f;
    // The colour is that of a surface without a texture, as AperturePBR's
    // diffuse_color_constant: it takes the material's place there instead of
    // tinting it. modAlbedo is the colour the mod's file gives (-1: none); over
    // a texture it does nothing, and only a colour edited since tints it.
    bool albedoReplaces = false;
    float modAlbedo[3] = {-1.f, -1.f, -1.f};

    // Roughness (post-evaluation scale + bias; set scale=0 for constant = bias)
    float roughnessScale = 1.f;
    float roughnessBias = 0.f;
    bool overridePbrBlur = false;
    float pbrBlur = 0.f;

    // Metallic (post-evaluation scale + bias; set scale=0 for constant = bias)
    float metallicScale = 1.f;
    float metallicBias = 0.f;
    bool overrideMetalColor = false;
    float metalColor[3] = {1.f, 1.f, 1.f};

    // Normal & specular
    float normalStrength = 1.f;
    bool flipNormalY = false;
    bool forcePbr = false;
    bool overrideDirectSpecular = false;
    bool suppressDirectSpecular = false;

    // Transparency & refraction
    SurfaceMode surfaceMode = SurfaceMode::Keep;
    bool overrideOpacity = false;
    float opacity = 1.f;
    bool overrideAlphaTest = false;
    uint32_t alphaTestCompare = 7; // 0 never, 1 <, 2 ==, 3 <=, 4 >, 5 !=, 6 >=, 7 always
    float alphaTestReference = 0.5f;
    bool overrideBlendType = false;
    int blendType = 0; // scene::blendTypeFactors (0..10)
    bool invertedBlend = false;

    bool overrideRefractiveIndex = false;
    float refractiveIndex = 1.5f;
    bool overrideTransmittanceColor = false;
    float transmittanceColor[3] = {1.f, 1.f, 1.f};
    bool overrideTransmittanceDistance = false;
    float transmittanceDistance = 1.f;
    bool overrideThinWall = false;
    bool thinWall = true;
    float thinWallThickness = 1.f;
    bool overrideFogBody = false;
    bool fogBody = false;
    float fogStart = 0.f;
    float fogEnd = 128.f;
    float refractTint[3] = {1.f, 1.f, 1.f};
    bool overrideCaustics = false;
    bool caustics = false;

    // Emission & self-illumination
    bool overrideEmission = false;
    float emissiveColor[3] = {1.f, 1.f, 1.f};
    float emissiveIntensity = 0.f;
    bool suppressEmissionLight = false;
    bool overrideSelfIllumination = false;
    uint8_t selfIllumination = 0; // 0 off, 1 none (unlit), 2 albedo alpha, 3 emissive alpha
    float selfIlluminationScale = 1.f;

    // Iridescence / thin film
    bool overrideIridescence = false;
    float iridescenceStrength = 0.f;
    float iridescenceIor = 1.5f;
    float iridescenceThickness = 200.f;
    float iridescenceMin = 100.f;
    float iridescenceMax = 800.f;
    float iridescenceFlowAmplitude = 0.f;
    float iridescenceFlowScale = 1.f;
    float iridescenceFlowSpeed = 0.1f;
    float iridescenceStructural = 0.f;
    bool iridescenceFromAlpha = false;

    // OpenPBR's layers (scene::Material::openPbr; opaque materials only)
    bool overrideLayers = false;
    Material::OpenPbr layers;
    // The layers' maps (remixapi_MaterialOpenPbrEXT's textures, and the
    // material's tangent texture) as UTF-8: a file's absolute path, or 0x and
    // the hash of a texture the game uploaded. Empty keeps the material's own
    // map. NativeResources loads them; layers' own texture pointers stay empty.
    std::string layerWeightMap, layerTintMap, layerSpecularMap, layerCoatMap, layerRoughnessMap, layerCoatNormalMap,
        layerTangentMap, layerCoatTangentMap, layerIndexMap, layerTransmissionMap, layerScatterMap;

    // Subsurface scattering
    bool overrideSubsurface = false;
    float sssWeight = 1.f;
    bool sssDiffusionProfile = true;
    float sssRadius[3] = {0.5f, 0.5f, 0.5f};
    float sssRadiusScale = 200.f;
    float sssMaxSampleRadius = 1.f;
    float sssAnisotropy = 0.f;
    float sssTransmittance[3] = {1.f, 1.f, 1.f};
    float sssMeasurementDistance = 1.f;
    float sssSingleScatteringAlbedo[3] = {0.5f, 0.5f, 0.5f};

    // Height-map displacement (docs/features/sccr-displacement.md): the
    // depths below and above the mesh of a material that has a height map
    // (RTX Remix's displace_in / displace_out; 0..65504). A material without
    // one stays flat.
    bool overrideDisplacement = false;
    float displaceIn = 0.05f;
    float displaceOut = 0.f;

    bool operator==(const MaterialOverride &) const = default;
    bool isIdentity() const { return *this == MaterialOverride{}; }
  };

  using MaterialOverrideMap = std::unordered_map<uint64_t, MaterialOverride>;

  // Applies an active MaterialOverride onto a copy of `base`. `textured`: the
  // base has an albedo texture of its own, not the default one.
  std::shared_ptr<Material> applyMaterialOverride(const std::shared_ptr<Material> &base,
                                                  const MaterialOverride &ov, bool textured = true);

  // Result of a viewport surface pick against the current scene.
  struct PickedSurface {
    uint64_t textureHash = 0;
    uint64_t materialHash = 0;
    float distance = 0.f;
    float position[3] = {};
    float normal[3] = {};
    bool translucent = false;
    bool decal = false;
  };

} // namespace remix::scene
