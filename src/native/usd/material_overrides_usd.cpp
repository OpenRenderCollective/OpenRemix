#include "usd/material_overrides_usd.h"
#include "platform/utf8_path.h"
#include "usd/loader.h"

#include <pxr/base/gf/vec3f.h>
#include <pxr/base/tf/token.h>
#include <pxr/base/vt/value.h>
#include <pxr/usd/sdf/assetPath.h>
#include <pxr/usd/sdf/attributeSpec.h>
#include <pxr/usd/sdf/layer.h>
#include <pxr/usd/sdf/path.h>
#include <pxr/usd/sdf/primSpec.h>
#include <pxr/usd/sdf/types.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <vector>

PXR_NAMESPACE_USING_DIRECTIVE

namespace remix::usd {
  namespace {
    namespace fs = std::filesystem;

    std::string hexHash(uint64_t hash) {
      char buf[17];
      std::snprintf(buf, sizeof(buf), "%016llX", static_cast<unsigned long long>(hash));
      return buf;
    }

    std::string utf8(const fs::path &p) {
      const auto s = p.u8string();
      return {s.begin(), s.end()};
    }

    bool hasTextureInputs(const SdfPrimSpecHandle &shader) {
      if (!shader)
        return false;
      static const char *kTexAttrs[] = {
          "inputs:diffuse_texture",        "inputs:normalmap_texture",
          "inputs:reflectionroughness_texture", "inputs:metallic_texture",
          "inputs:emissive_mask_texture",  "inputs:transmittance_texture",
          "inputs:subsurface_transmittance_texture", "inputs:subsurface_thickness_texture",
          "inputs:subsurface_single_scattering_texture", "inputs:subsurface_radius_texture",
          "openremix:iridescence:thicknessTexture", "openremix:gradient:texture",
          "openremix:blendModulation:mask"};
      for (const char *name : kTexAttrs) {
        if (auto attr = shader->GetAttributeAtPath(shader->GetPath().AppendProperty(TfToken(name)))) {
          SdfAssetPath asset;
          if (attr->GetDefaultValue().IsHolding<SdfAssetPath>()) {
            asset = attr->GetDefaultValue().UncheckedGet<SdfAssetPath>();
            if (!asset.GetAssetPath().empty())
              return true;
          }
        }
      }
      return false;
    }

    template <typename T> bool readAttr(const SdfPrimSpecHandle &prim, const char *name, T &out) {
      if (!prim)
        return false;
      const auto attr = prim->GetAttributeAtPath(prim->GetPath().AppendProperty(TfToken(name)));
      if (!attr || !attr->HasDefaultValue())
        return false;
      const VtValue v = attr->GetDefaultValue();
      if (v.IsHolding<T>()) {
        out = v.UncheckedGet<T>();
        return true;
      }
      const VtValue cast = VtValue::Cast<T>(v);
      if (cast.IsHolding<T>()) {
        out = cast.UncheckedGet<T>();
        return true;
      }
      return false;
    }

    bool readVec3(const SdfPrimSpecHandle &prim, const char *name, float out[3]) {
      GfVec3f v;
      if (!readAttr(prim, name, v))
        return false;
      out[0] = v[0];
      out[1] = v[1];
      out[2] = v[2];
      return true;
    }

    void setAttr(const SdfPrimSpecHandle &prim, const char *name, const SdfValueTypeName &type, const VtValue &val,
                 bool custom = false, SdfVariability variability = SdfVariabilityVarying) {
      const SdfPath propPath = prim->GetPath().AppendProperty(TfToken(name));
      SdfAttributeSpecHandle attr = prim->GetAttributeAtPath(propPath);
      if (!attr)
        attr = SdfAttributeSpec::New(prim, name, type, variability, custom);
      if (attr)
        attr->SetDefaultValue(val);
    }

    void removeAttr(const SdfPrimSpecHandle &prim, const char *name) {
      if (!prim)
        return;
      if (auto prop = prim->GetPropertyAtPath(prim->GetPath().AppendProperty(TfToken(name))))
        prim->RemoveProperty(prop);
    }

    // All attributes managed by the Material PBR Editor on /RootNode/Looks/mat_<HASH>/Shader.
    constexpr const char *kManagedAttrs[] = {
        "openremix:materialOverride",
        "openremix:override:enabled",
        "info:mdl:sourceAsset",
        "info:mdl:sourceAsset:subIdentifier",
        "inputs:diffuse_color_constant",
        "openremix:albedo:tint",
        "openremix:albedo:scale",
        "openremix:albedo:bias",
        "inputs:reflection_roughness_constant",
        "openremix:roughness:scale",
        "openremix:roughness:bias",
        "openremix:roughness:blurLod",
        "openremix:hexTiling:cellSize",
        "openremix:hexTiling:blendSharpness",
        "openremix:hexTiling:heightInfluence",
        "openremix:hexTiling:rotate",
        "inputs:metallic_constant",
        "openremix:metallic:scale",
        "openremix:metallic:bias",
        "openremix:metal:color",
        "openremix:normal:strength",
        "openremix:normal:flipY",
        "openremix:forcePbr",
        "openremix:directSpecular",
        "inputs:ior_constant",
        "inputs:transmittance_color",
        "inputs:transmittance_measurement_distance",
        "inputs:thin_walled",
        "inputs:thin_wall_thickness",
        "openremix:fog:enabled",
        "openremix:fog:start",
        "openremix:fog:end",
        "openremix:fog:refractTint",
        "openremix:caustics",
        "inputs:opacity_constant",
        "inputs:use_legacy_alpha_state",
        "inputs:alpha_test_type",
        "inputs:alpha_test_reference_value",
        "inputs:blend_enabled",
        "inputs:blend_type",
        "inputs:inverted_blend",
        "inputs:enable_emission",
        "inputs:emissive_color_constant",
        "inputs:emissive_intensity",
        "openremix:emission:suppressLight",
        "openremix:selfIllumination:mode",
        "openremix:selfIllumination:scale",
        "inputs:enable_thin_film",
        "inputs:thin_film_thickness_constant",
        "inputs:thin_film_thickness_from_albedo_alpha",
        "openremix:iridescence:strength",
        "openremix:iridescence:filmIor",
        "openremix:iridescence:flowAmplitude",
        "openremix:iridescence:flowScale",
        "openremix:iridescence:flowSpeed",
        "openremix:iridescence:structural",
        "openremix:openpbr:baseWeight",
        "openremix:openpbr:baseDiffuseRoughness",
        "openremix:openpbr:specularWeight",
        "openremix:openpbr:specularIor",
        "openremix:openpbr:specularRoughnessAnisotropy",
        "openremix:openpbr:coatWeight",
        "openremix:openpbr:coatRoughness",
        "openremix:openpbr:coatIor",
        "openremix:openpbr:coatDarkening",
        "openremix:openpbr:fuzzWeight",
        "openremix:openpbr:fuzzRoughness",
        "openremix:openpbr:specularColor",
        "openremix:openpbr:coatColor",
        "openremix:openpbr:fuzzColor",
        "openremix:openpbr:coatRoughnessAnisotropy",
        "openremix:openpbr:tangentRotation",
        "openremix:openpbr:transmissionWeight",
        "openremix:openpbr:transmissionScatter",
        "openremix:openpbr:transmissionDispersionScale",
        "openremix:openpbr:transmissionDispersionAbbeNumber",
        "openremix:openpbr:baseColor",
        "openremix:openpbr:weightTexture",
        "openremix:openpbr:tintTexture",
        "openremix:openpbr:specularTexture",
        "openremix:openpbr:coatTexture",
        "openremix:openpbr:roughnessTexture",
        "openremix:openpbr:coatNormalTexture",
        "openremix:openpbr:tangentTexture",
        "openremix:openpbr:coatTangentRotation",
        "openremix:openpbr:transmissionScatterAnisotropy",
        "openremix:openpbr:coatTangentTexture",
        "openremix:openpbr:indexTexture",
        "openremix:openpbr:transmissionTexture",
        "openremix:openpbr:scatterTexture",
        "inputs:subsurface_diffusion_profile",
        "inputs:subsurface_radius",
        "inputs:subsurface_radius_scale",
        "inputs:subsurface_max_sample_radius",
        "inputs:subsurface_volumetric_anisotropy",
        "inputs:subsurface_transmittance_color",
        "inputs:subsurface_measurement_distance",
        "inputs:subsurface_single_scattering_albedo",
        "openremix:subsurface:weight"};

    bool hashName(const std::string &text) {
      return text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
    }
    // A layer map as the mod file names it: beside or below the mod, relative
    // to it; a texture's hash and any other file, as given.
    std::string mapAsset(const std::string &map, const fs::path &modDir) {
      if (hashName(map))
        return map;
      const fs::path file = utf8Path(map).lexically_normal();
      const fs::path relative = file.lexically_relative(modDir);
      const auto generic = [](const fs::path &p) {
        const auto s = p.generic_u8string();
        return std::string(s.begin(), s.end());
      };
      if (relative.empty() || *relative.begin() == "..")
        return generic(file);
      return "./" + generic(relative);
    }
    std::string assetMap(const std::string &asset, const fs::path &modDir) {
      if (asset.empty() || hashName(asset))
        return asset;
      const fs::path file = utf8Path(asset);
      return utf8((file.is_absolute() ? file : modDir / file).lexically_normal());
    }

    // The override's layer maps and their attributes.
    template <typename Override> auto layerMaps(Override &ov) {
      return std::array{std::pair{"openremix:openpbr:weightTexture", &ov.layerWeightMap},
                        std::pair{"openremix:openpbr:tintTexture", &ov.layerTintMap},
                        std::pair{"openremix:openpbr:specularTexture", &ov.layerSpecularMap},
                        std::pair{"openremix:openpbr:coatTexture", &ov.layerCoatMap},
                        std::pair{"openremix:openpbr:roughnessTexture", &ov.layerRoughnessMap},
                        std::pair{"openremix:openpbr:coatNormalTexture", &ov.layerCoatNormalMap},
                        std::pair{"openremix:openpbr:tangentTexture", &ov.layerTangentMap},
                        std::pair{"openremix:openpbr:coatTangentTexture", &ov.layerCoatTangentMap},
                        std::pair{"openremix:openpbr:indexTexture", &ov.layerIndexMap},
                        std::pair{"openremix:openpbr:transmissionTexture", &ov.layerTransmissionMap},
                        std::pair{"openremix:openpbr:scatterTexture", &ov.layerScatterMap}};
    }

    void clearManagedAttrs(const SdfPrimSpecHandle &shader) {
      for (const char *name : kManagedAttrs)
        removeAttr(shader, name);
    }

    void writeOverrideToShader(const SdfPrimSpecHandle &shader, const scene::MaterialOverride &ov,
                               const fs::path &modDir) {
      clearManagedAttrs(shader);
      setAttr(shader, "openremix:materialOverride", SdfValueTypeNames->Bool, VtValue(true), true);
      if (!ov.enabled)
        setAttr(shader, "openremix:override:enabled", SdfValueTypeNames->Bool, VtValue(false), true);

      // Surface mode (RTX Remix AperturePBR MDL selection)
      if (ov.surfaceMode == scene::MaterialOverride::SurfaceMode::Translucent) {
        setAttr(shader, "info:mdl:sourceAsset", SdfValueTypeNames->Asset,
                VtValue(SdfAssetPath("AperturePBR_Translucent.mdl")), false, SdfVariabilityUniform);
        setAttr(shader, "info:mdl:sourceAsset:subIdentifier", SdfValueTypeNames->Token,
                VtValue(TfToken("AperturePBR_Translucent")), false, SdfVariabilityUniform);
      } else if (ov.surfaceMode == scene::MaterialOverride::SurfaceMode::Opaque) {
        setAttr(shader, "info:mdl:sourceAsset", SdfValueTypeNames->Asset,
                VtValue(SdfAssetPath("AperturePBR_Opacity.mdl")), false, SdfVariabilityUniform);
        setAttr(shader, "info:mdl:sourceAsset:subIdentifier", SdfValueTypeNames->Token,
                VtValue(TfToken("AperturePBR_Opacity")), false, SdfVariabilityUniform);
      }

      // Albedo
      const bool customTint = ov.albedoTint[0] != 1.f || ov.albedoTint[1] != 1.f || ov.albedoTint[2] != 1.f;
      if (customTint || ov.albedoScale != 1.f) {
        const GfVec3f combined(std::max(0.f, ov.albedoTint[0] * ov.albedoScale),
                               std::max(0.f, ov.albedoTint[1] * ov.albedoScale),
                               std::max(0.f, ov.albedoTint[2] * ov.albedoScale));
        setAttr(shader, "inputs:diffuse_color_constant", SdfValueTypeNames->Color3f, VtValue(combined));
        if (customTint)
          setAttr(shader, "openremix:albedo:tint", SdfValueTypeNames->Color3f,
                  VtValue(GfVec3f(ov.albedoTint[0], ov.albedoTint[1], ov.albedoTint[2])), true);
        if (ov.albedoScale != 1.f)
          setAttr(shader, "openremix:albedo:scale", SdfValueTypeNames->Float, VtValue(ov.albedoScale), true);
      }
      if (ov.albedoBias != 0.f)
        setAttr(shader, "openremix:albedo:bias", SdfValueTypeNames->Float, VtValue(ov.albedoBias), true);

      // Roughness
      if (ov.roughnessScale != 1.f || ov.roughnessBias != 0.f) {
        const float rtxRough = std::clamp(
            ov.roughnessScale == 0.f ? ov.roughnessBias : (0.5f * ov.roughnessScale + ov.roughnessBias), 0.f, 1.f);
        setAttr(shader, "inputs:reflection_roughness_constant", SdfValueTypeNames->Float, VtValue(rtxRough));
        setAttr(shader, "openremix:roughness:scale", SdfValueTypeNames->Float, VtValue(ov.roughnessScale), true);
        setAttr(shader, "openremix:roughness:bias", SdfValueTypeNames->Float, VtValue(ov.roughnessBias), true);
      }
      if (ov.overridePbrBlur)
        setAttr(shader, "openremix:roughness:blurLod", SdfValueTypeNames->Float, VtValue(ov.pbrBlur), true);
      if (ov.overrideHexTiling) {
        setAttr(shader, "openremix:hexTiling:cellSize", SdfValueTypeNames->Float, VtValue(ov.hexTiling.cellSize), true);
        setAttr(shader, "openremix:hexTiling:blendSharpness", SdfValueTypeNames->Float,
                VtValue(ov.hexTiling.sharpness), true);
        setAttr(shader, "openremix:hexTiling:heightInfluence", SdfValueTypeNames->Float,
                VtValue(ov.hexTiling.heightInfluence), true);
        setAttr(shader, "openremix:hexTiling:rotate", SdfValueTypeNames->Bool, VtValue(ov.hexTiling.rotate), true);
      }

      // Metallic
      if (ov.metallicScale != 1.f || ov.metallicBias != 0.f) {
        const float rtxMetal = std::clamp(ov.metallicBias, 0.f, 1.f);
        setAttr(shader, "inputs:metallic_constant", SdfValueTypeNames->Float, VtValue(rtxMetal));
        setAttr(shader, "openremix:metallic:scale", SdfValueTypeNames->Float, VtValue(ov.metallicScale), true);
        setAttr(shader, "openremix:metallic:bias", SdfValueTypeNames->Float, VtValue(ov.metallicBias), true);
      }
      if (ov.overrideMetalColor)
        setAttr(shader, "openremix:metal:color", SdfValueTypeNames->Color3f,
                VtValue(GfVec3f(ov.metalColor[0], ov.metalColor[1], ov.metalColor[2])), true);

      // Normal
      if (ov.normalStrength != 1.f)
        setAttr(shader, "openremix:normal:strength", SdfValueTypeNames->Float, VtValue(ov.normalStrength), true);
      if (ov.flipNormalY)
        setAttr(shader, "openremix:normal:flipY", SdfValueTypeNames->Bool, VtValue(true), true);

      // PBR / direct specular
      if (ov.forcePbr)
        setAttr(shader, "openremix:forcePbr", SdfValueTypeNames->Bool, VtValue(true), true);
      if (ov.overrideDirectSpecular)
        setAttr(shader, "openremix:directSpecular", SdfValueTypeNames->Bool, VtValue(!ov.suppressDirectSpecular), true);

      // Transparency & Refraction (AperturePBR_Translucent standard inputs)
      if (ov.overrideRefractiveIndex)
        setAttr(shader, "inputs:ior_constant", SdfValueTypeNames->Float, VtValue(ov.refractiveIndex));
      if (ov.overrideTransmittanceColor)
        setAttr(shader, "inputs:transmittance_color", SdfValueTypeNames->Color3f,
                VtValue(GfVec3f(ov.transmittanceColor[0], ov.transmittanceColor[1], ov.transmittanceColor[2])));
      if (ov.overrideTransmittanceDistance)
        setAttr(shader, "inputs:transmittance_measurement_distance", SdfValueTypeNames->Float,
                VtValue(ov.transmittanceDistance));
      if (ov.overrideThinWall) {
        setAttr(shader, "inputs:thin_walled", SdfValueTypeNames->Bool, VtValue(ov.thinWall));
        setAttr(shader, "inputs:thin_wall_thickness", SdfValueTypeNames->Float, VtValue(ov.thinWallThickness));
      }
      if (ov.overrideFogBody) {
        setAttr(shader, "openremix:fog:enabled", SdfValueTypeNames->Bool, VtValue(ov.fogBody), true);
        setAttr(shader, "openremix:fog:start", SdfValueTypeNames->Float, VtValue(ov.fogStart), true);
        setAttr(shader, "openremix:fog:end", SdfValueTypeNames->Float, VtValue(ov.fogEnd), true);
        setAttr(shader, "openremix:fog:refractTint", SdfValueTypeNames->Color3f,
                VtValue(GfVec3f(ov.refractTint[0], ov.refractTint[1], ov.refractTint[2])), true);
      }
      if (ov.overrideCaustics)
        setAttr(shader, "openremix:caustics", SdfValueTypeNames->Bool, VtValue(ov.caustics), true);

      // Opacity / Alpha / Blend (AperturePBR_Opacity standard inputs)
      if (ov.overrideOpacity)
        setAttr(shader, "inputs:opacity_constant", SdfValueTypeNames->Float, VtValue(ov.opacity));
      if (ov.overrideAlphaTest || ov.overrideBlendType)
        setAttr(shader, "inputs:use_legacy_alpha_state", SdfValueTypeNames->Bool, VtValue(false));
      if (ov.overrideAlphaTest) {
        setAttr(shader, "inputs:alpha_test_type", SdfValueTypeNames->Int, VtValue(int(ov.alphaTestCompare)));
        setAttr(shader, "inputs:alpha_test_reference_value", SdfValueTypeNames->Int,
                VtValue(int(std::lround(std::clamp(ov.alphaTestReference, 0.f, 1.f) * 255.f))));
      }
      if (ov.overrideBlendType) {
        setAttr(shader, "inputs:blend_enabled", SdfValueTypeNames->Bool, VtValue(true));
        setAttr(shader, "inputs:blend_type", SdfValueTypeNames->Int, VtValue(ov.blendType));
        setAttr(shader, "inputs:inverted_blend", SdfValueTypeNames->Bool, VtValue(ov.invertedBlend));
      }

      // Emission & Self-Illumination
      if (ov.overrideEmission) {
        setAttr(shader, "inputs:enable_emission", SdfValueTypeNames->Bool, VtValue(ov.emissiveIntensity > 0.f));
        setAttr(shader, "inputs:emissive_color_constant", SdfValueTypeNames->Color3f,
                VtValue(GfVec3f(ov.emissiveColor[0], ov.emissiveColor[1], ov.emissiveColor[2])));
        setAttr(shader, "inputs:emissive_intensity", SdfValueTypeNames->Float, VtValue(ov.emissiveIntensity));
        if (ov.suppressEmissionLight)
          setAttr(shader, "openremix:emission:suppressLight", SdfValueTypeNames->Bool, VtValue(true), true);
      }
      if (ov.overrideSelfIllumination) {
        setAttr(shader, "openremix:selfIllumination:mode", SdfValueTypeNames->Int, VtValue(int(ov.selfIllumination)),
                true);
        setAttr(shader, "openremix:selfIllumination:scale", SdfValueTypeNames->Float, VtValue(ov.selfIlluminationScale),
                true);
      }

      // OpenPBR's layers: every field, so that reading any back reads them all.
      if (ov.overrideLayers) {
        setAttr(shader, "openremix:openpbr:baseWeight", SdfValueTypeNames->Float, VtValue(ov.layers.baseWeight), true);
        setAttr(shader, "openremix:openpbr:baseDiffuseRoughness", SdfValueTypeNames->Float, VtValue(ov.layers.diffuseRoughness), true);
        setAttr(shader, "openremix:openpbr:specularWeight", SdfValueTypeNames->Float, VtValue(ov.layers.specularWeight), true);
        setAttr(shader, "openremix:openpbr:specularIor", SdfValueTypeNames->Float, VtValue(ov.layers.specularIor), true);
        setAttr(shader, "openremix:openpbr:specularRoughnessAnisotropy", SdfValueTypeNames->Float, VtValue(ov.layers.anisotropy), true);
        setAttr(shader, "openremix:openpbr:coatWeight", SdfValueTypeNames->Float, VtValue(ov.layers.coatWeight), true);
        setAttr(shader, "openremix:openpbr:coatRoughness", SdfValueTypeNames->Float, VtValue(ov.layers.coatRoughness), true);
        setAttr(shader, "openremix:openpbr:coatIor", SdfValueTypeNames->Float, VtValue(ov.layers.coatIor), true);
        setAttr(shader, "openremix:openpbr:coatDarkening", SdfValueTypeNames->Float, VtValue(ov.layers.coatDarkening), true);
        setAttr(shader, "openremix:openpbr:fuzzWeight", SdfValueTypeNames->Float, VtValue(ov.layers.fuzzWeight), true);
        setAttr(shader, "openremix:openpbr:fuzzRoughness", SdfValueTypeNames->Float, VtValue(ov.layers.fuzzRoughness), true);
        setAttr(shader, "openremix:openpbr:specularColor", SdfValueTypeNames->Color3f,
                VtValue(GfVec3f(ov.layers.specularColor[0], ov.layers.specularColor[1], ov.layers.specularColor[2])), true);
        setAttr(shader, "openremix:openpbr:coatColor", SdfValueTypeNames->Color3f,
                VtValue(GfVec3f(ov.layers.coatColor[0], ov.layers.coatColor[1], ov.layers.coatColor[2])), true);
        setAttr(shader, "openremix:openpbr:fuzzColor", SdfValueTypeNames->Color3f,
                VtValue(GfVec3f(ov.layers.fuzzColor[0], ov.layers.fuzzColor[1], ov.layers.fuzzColor[2])), true);
        setAttr(shader, "openremix:openpbr:coatRoughnessAnisotropy", SdfValueTypeNames->Float,
                VtValue(ov.layers.coatAnisotropy), true);
        setAttr(shader, "openremix:openpbr:tangentRotation", SdfValueTypeNames->Float, VtValue(ov.layers.tangentRotation),
                true);
        setAttr(shader, "openremix:openpbr:transmissionWeight", SdfValueTypeNames->Float,
                VtValue(ov.layers.transmissionWeight), true);
        setAttr(shader, "openremix:openpbr:transmissionScatter", SdfValueTypeNames->Color3f,
                VtValue(GfVec3f(ov.layers.scatter[0], ov.layers.scatter[1], ov.layers.scatter[2])), true);
        setAttr(shader, "openremix:openpbr:transmissionDispersionScale", SdfValueTypeNames->Float,
                VtValue(ov.layers.dispersionScale), true);
        setAttr(shader, "openremix:openpbr:transmissionDispersionAbbeNumber", SdfValueTypeNames->Float,
                VtValue(ov.layers.dispersionAbbe), true);
        setAttr(shader, "openremix:openpbr:baseColor", SdfValueTypeNames->Color3f,
                VtValue(GfVec3f(ov.layers.baseColor[0], ov.layers.baseColor[1], ov.layers.baseColor[2])), true);
        setAttr(shader, "openremix:openpbr:coatTangentRotation", SdfValueTypeNames->Float,
                VtValue(ov.layers.coatTangentRotation), true);
        setAttr(shader, "openremix:openpbr:transmissionScatterAnisotropy", SdfValueTypeNames->Float,
                VtValue(ov.layers.scatterAnisotropy), true);
        for (const auto &[name, map] : layerMaps(ov))
          if (!map->empty())
            setAttr(shader, name, SdfValueTypeNames->Asset, VtValue(SdfAssetPath(mapAsset(*map, modDir))), true);
      }

      // Iridescence (Thin Film)
      if (ov.overrideIridescence) {
        setAttr(shader, "inputs:enable_thin_film", SdfValueTypeNames->Bool, VtValue(ov.iridescenceStrength > 0.f));
        setAttr(shader, "inputs:thin_film_thickness_constant", SdfValueTypeNames->Float,
                VtValue(ov.iridescenceThickness));
        setAttr(shader, "inputs:thin_film_thickness_from_albedo_alpha", SdfValueTypeNames->Bool,
                VtValue(ov.iridescenceFromAlpha));
        setAttr(shader, "openremix:iridescence:strength", SdfValueTypeNames->Float, VtValue(ov.iridescenceStrength),
                true);
        setAttr(shader, "openremix:iridescence:filmIor", SdfValueTypeNames->Float, VtValue(ov.iridescenceIor), true);
        setAttr(shader, "openremix:iridescence:flowAmplitude", SdfValueTypeNames->Float,
                VtValue(ov.iridescenceFlowAmplitude), true);
        setAttr(shader, "openremix:iridescence:flowScale", SdfValueTypeNames->Float, VtValue(ov.iridescenceFlowScale),
                true);
        setAttr(shader, "openremix:iridescence:flowSpeed", SdfValueTypeNames->Float, VtValue(ov.iridescenceFlowSpeed),
                true);
        setAttr(shader, "openremix:iridescence:structural", SdfValueTypeNames->Float,
                VtValue(ov.iridescenceStructural), true);
      }

      // Subsurface Scattering
      if (ov.overrideSubsurface) {
        setAttr(shader, "inputs:subsurface_diffusion_profile", SdfValueTypeNames->Bool,
                VtValue(ov.sssDiffusionProfile));
        setAttr(shader, "inputs:subsurface_radius", SdfValueTypeNames->Color3f,
                VtValue(GfVec3f(ov.sssRadius[0], ov.sssRadius[1], ov.sssRadius[2])));
        setAttr(shader, "inputs:subsurface_radius_scale", SdfValueTypeNames->Float, VtValue(ov.sssRadiusScale));
        setAttr(shader, "inputs:subsurface_max_sample_radius", SdfValueTypeNames->Float,
                VtValue(ov.sssMaxSampleRadius));
        setAttr(shader, "inputs:subsurface_volumetric_anisotropy", SdfValueTypeNames->Float, VtValue(ov.sssAnisotropy));
        setAttr(shader, "inputs:subsurface_transmittance_color", SdfValueTypeNames->Color3f,
                VtValue(GfVec3f(ov.sssTransmittance[0], ov.sssTransmittance[1], ov.sssTransmittance[2])));
        setAttr(shader, "inputs:subsurface_measurement_distance", SdfValueTypeNames->Float,
                VtValue(ov.sssMeasurementDistance));
        setAttr(shader, "inputs:subsurface_single_scattering_albedo", SdfValueTypeNames->Color3f,
                VtValue(GfVec3f(ov.sssSingleScatteringAlbedo[0], ov.sssSingleScatteringAlbedo[1],
                                ov.sssSingleScatteringAlbedo[2])));
        setAttr(shader, "openremix:subsurface:weight", SdfValueTypeNames->Float, VtValue(ov.sssWeight), true);
      }

      // Height-map displacement (the height map itself stays the material's)
      if (ov.overrideDisplacement) {
        setAttr(shader, "inputs:displace_in", SdfValueTypeNames->Float, VtValue(ov.displaceIn));
        setAttr(shader, "inputs:displace_out", SdfValueTypeNames->Float, VtValue(ov.displaceOut));
      }
    }

    bool readOverrideFromShader(const SdfPrimSpecHandle &shader, scene::MaterialOverride &ov, const fs::path &modDir) {
      if (!shader)
        return false;
      bool marker = false;
      const bool hasMarker = readAttr(shader, "openremix:materialOverride", marker) && marker;
      // Only treat as an editor MaterialOverride when marked OR when no replacement textures
      // are authored on the shader (so pure RTX Remix constant-parameter mods are editable too).
      if (!hasMarker && hasTextureInputs(shader))
        return false;

      ov = scene::MaterialOverride{};
      bool enabled = true;
      if (readAttr(shader, "openremix:override:enabled", enabled))
        ov.enabled = enabled;

      // Surface mode
      SdfAssetPath mdlAsset;
      if (readAttr(shader, "info:mdl:sourceAsset", mdlAsset)) {
        const auto &p = mdlAsset.GetAssetPath();
        if (p.find("Translucent") != std::string::npos)
          ov.surfaceMode = scene::MaterialOverride::SurfaceMode::Translucent;
        else if (p.find("Opacity") != std::string::npos)
          ov.surfaceMode = scene::MaterialOverride::SurfaceMode::Opaque;
      }

      // Albedo
      const bool gotTint = readVec3(shader, "openremix:albedo:tint", ov.albedoTint);
      const bool gotScale = readAttr(shader, "openremix:albedo:scale", ov.albedoScale);
      if (!gotTint && !gotScale) {
        float c[3];
        if (readVec3(shader, "inputs:diffuse_color_constant", c)) {
          const float peak = std::max({c[0], c[1], c[2]});
          if (peak > 1.f) {
            ov.albedoScale = peak;
            ov.albedoTint[0] = c[0] / peak;
            ov.albedoTint[1] = c[1] / peak;
            ov.albedoTint[2] = c[2] / peak;
          } else {
            ov.albedoTint[0] = c[0];
            ov.albedoTint[1] = c[1];
            ov.albedoTint[2] = c[2];
          }
        }
      }
      readAttr(shader, "openremix:albedo:bias", ov.albedoBias);

      // Roughness
      const bool gotRScale = readAttr(shader, "openremix:roughness:scale", ov.roughnessScale);
      const bool gotRBias = readAttr(shader, "openremix:roughness:bias", ov.roughnessBias);
      if (!gotRScale && !gotRBias) {
        float r = 0.5f;
        if (readAttr(shader, "inputs:reflection_roughness_constant", r)) {
          ov.roughnessScale = 0.f;
          ov.roughnessBias = r;
        }
      }
      if (readAttr(shader, "openremix:roughness:blurLod", ov.pbrBlur))
        ov.overridePbrBlur = true;
      if (readAttr(shader, "openremix:hexTiling:cellSize", ov.hexTiling.cellSize)) {
        ov.overrideHexTiling = true;
        readAttr(shader, "openremix:hexTiling:blendSharpness", ov.hexTiling.sharpness);
        readAttr(shader, "openremix:hexTiling:heightInfluence", ov.hexTiling.heightInfluence);
        readAttr(shader, "openremix:hexTiling:rotate", ov.hexTiling.rotate);
      }

      // Metallic
      const bool gotMScale = readAttr(shader, "openremix:metallic:scale", ov.metallicScale);
      const bool gotMBias = readAttr(shader, "openremix:metallic:bias", ov.metallicBias);
      if (!gotMScale && !gotMBias) {
        float m = 0.f;
        if (readAttr(shader, "inputs:metallic_constant", m)) {
          ov.metallicScale = 0.f;
          ov.metallicBias = m;
        }
      }
      if (readVec3(shader, "openremix:metal:color", ov.metalColor))
        ov.overrideMetalColor = true;

      // Normal
      readAttr(shader, "openremix:normal:strength", ov.normalStrength);
      readAttr(shader, "openremix:normal:flipY", ov.flipNormalY);

      // PBR / direct specular
      readAttr(shader, "openremix:forcePbr", ov.forcePbr);
      bool directSpec = true;
      if (readAttr(shader, "openremix:directSpecular", directSpec)) {
        ov.overrideDirectSpecular = true;
        ov.suppressDirectSpecular = !directSpec;
      }

      // Transparency & Refraction
      if (readAttr(shader, "inputs:ior_constant", ov.refractiveIndex))
        ov.overrideRefractiveIndex = true;
      if (readVec3(shader, "inputs:transmittance_color", ov.transmittanceColor))
        ov.overrideTransmittanceColor = true;
      if (readAttr(shader, "inputs:transmittance_measurement_distance", ov.transmittanceDistance))
        ov.overrideTransmittanceDistance = true;
      bool thinWall = false;
      float thinThick = 0.f;
      const bool gotThin = readAttr(shader, "inputs:thin_walled", thinWall);
      const bool gotThick = readAttr(shader, "inputs:thin_wall_thickness", thinThick);
      if (gotThin || gotThick) {
        ov.overrideThinWall = true;
        ov.thinWall = thinWall;
        ov.thinWallThickness = thinThick;
      }
      bool fogEnabled = false;
      if (readAttr(shader, "openremix:fog:enabled", fogEnabled)) {
        ov.overrideFogBody = true;
        ov.fogBody = fogEnabled;
        readAttr(shader, "openremix:fog:start", ov.fogStart);
        readAttr(shader, "openremix:fog:end", ov.fogEnd);
        readVec3(shader, "openremix:fog:refractTint", ov.refractTint);
      }
      if (readAttr(shader, "openremix:caustics", ov.caustics))
        ov.overrideCaustics = true;

      // Opacity / Alpha / Blend
      if (readAttr(shader, "inputs:opacity_constant", ov.opacity))
        ov.overrideOpacity = true;
      int alphaCmp = 7;
      int alphaRef = 0;
      const bool gotAlphaCmp = readAttr(shader, "inputs:alpha_test_type", alphaCmp);
      const bool gotAlphaRef = readAttr(shader, "inputs:alpha_test_reference_value", alphaRef);
      if (gotAlphaCmp || gotAlphaRef) {
        ov.overrideAlphaTest = true;
        ov.alphaTestCompare = uint32_t(std::clamp(alphaCmp, 0, 7));
        ov.alphaTestReference = std::clamp(float(alphaRef) / 255.f, 0.f, 1.f);
      }
      int blendType = 0;
      bool invBlend = false;
      const bool gotBlendType = readAttr(shader, "inputs:blend_type", blendType);
      const bool gotInvBlend = readAttr(shader, "inputs:inverted_blend", invBlend);
      if (gotBlendType || gotInvBlend) {
        ov.overrideBlendType = true;
        ov.blendType = std::clamp(blendType, 0, 10);
        ov.invertedBlend = invBlend;
      }

      // Emission & Self-Illumination
      bool enableEm = false;
      const bool gotEnEm = readAttr(shader, "inputs:enable_emission", enableEm);
      const bool gotEmCol = readVec3(shader, "inputs:emissive_color_constant", ov.emissiveColor);
      const bool gotEmInt = readAttr(shader, "inputs:emissive_intensity", ov.emissiveIntensity);
      if (gotEnEm || gotEmCol || gotEmInt) {
        ov.overrideEmission = true;
        if (gotEnEm && !enableEm)
          ov.emissiveIntensity = 0.f;
        readAttr(shader, "openremix:emission:suppressLight", ov.suppressEmissionLight);
      }
      int siMode = 0;
      if (readAttr(shader, "openremix:selfIllumination:mode", siMode)) {
        ov.overrideSelfIllumination = true;
        ov.selfIllumination = uint8_t(std::clamp(siMode, 0, 3));
        readAttr(shader, "openremix:selfIllumination:scale", ov.selfIlluminationScale);
      }

      // OpenPBR's layers
      bool gotLayers = false;
      gotLayers |= readAttr(shader, "openremix:openpbr:baseWeight", ov.layers.baseWeight);
      gotLayers |= readAttr(shader, "openremix:openpbr:baseDiffuseRoughness", ov.layers.diffuseRoughness);
      gotLayers |= readAttr(shader, "openremix:openpbr:specularWeight", ov.layers.specularWeight);
      gotLayers |= readAttr(shader, "openremix:openpbr:specularIor", ov.layers.specularIor);
      gotLayers |= readAttr(shader, "openremix:openpbr:specularRoughnessAnisotropy", ov.layers.anisotropy);
      gotLayers |= readAttr(shader, "openremix:openpbr:coatWeight", ov.layers.coatWeight);
      gotLayers |= readAttr(shader, "openremix:openpbr:coatRoughness", ov.layers.coatRoughness);
      gotLayers |= readAttr(shader, "openremix:openpbr:coatIor", ov.layers.coatIor);
      gotLayers |= readAttr(shader, "openremix:openpbr:coatDarkening", ov.layers.coatDarkening);
      gotLayers |= readAttr(shader, "openremix:openpbr:fuzzWeight", ov.layers.fuzzWeight);
      gotLayers |= readAttr(shader, "openremix:openpbr:fuzzRoughness", ov.layers.fuzzRoughness);
      gotLayers |= readVec3(shader, "openremix:openpbr:specularColor", ov.layers.specularColor);
      gotLayers |= readVec3(shader, "openremix:openpbr:coatColor", ov.layers.coatColor);
      gotLayers |= readVec3(shader, "openremix:openpbr:fuzzColor", ov.layers.fuzzColor);
      gotLayers |= readAttr(shader, "openremix:openpbr:coatRoughnessAnisotropy", ov.layers.coatAnisotropy);
      gotLayers |= readAttr(shader, "openremix:openpbr:tangentRotation", ov.layers.tangentRotation);
      gotLayers |= readAttr(shader, "openremix:openpbr:transmissionWeight", ov.layers.transmissionWeight);
      gotLayers |= readVec3(shader, "openremix:openpbr:transmissionScatter", ov.layers.scatter);
      gotLayers |= readAttr(shader, "openremix:openpbr:transmissionDispersionScale", ov.layers.dispersionScale);
      gotLayers |= readAttr(shader, "openremix:openpbr:transmissionDispersionAbbeNumber", ov.layers.dispersionAbbe);
      gotLayers |= readVec3(shader, "openremix:openpbr:baseColor", ov.layers.baseColor);
      gotLayers |= readAttr(shader, "openremix:openpbr:coatTangentRotation", ov.layers.coatTangentRotation);
      gotLayers |= readAttr(shader, "openremix:openpbr:transmissionScatterAnisotropy", ov.layers.scatterAnisotropy);
      for (const auto &[name, map] : layerMaps(ov)) {
        SdfAssetPath asset;
        if (readAttr(shader, name, asset) && !asset.GetAssetPath().empty()) {
          *map = assetMap(asset.GetAssetPath(), modDir);
          gotLayers = true;
        }
      }
      ov.overrideLayers = gotLayers;

      // Iridescence
      bool enableFilm = false;
      const bool gotFilmEn = readAttr(shader, "inputs:enable_thin_film", enableFilm);
      const bool gotFilmStr = readAttr(shader, "openremix:iridescence:strength", ov.iridescenceStrength);
      if (gotFilmEn || gotFilmStr) {
        ov.overrideIridescence = true;
        if (gotFilmEn && !enableFilm && !gotFilmStr)
          ov.iridescenceStrength = 0.f;
        readAttr(shader, "inputs:thin_film_thickness_constant", ov.iridescenceThickness);
        readAttr(shader, "inputs:thin_film_thickness_from_albedo_alpha", ov.iridescenceFromAlpha);
        readAttr(shader, "openremix:iridescence:filmIor", ov.iridescenceIor);
        readAttr(shader, "openremix:iridescence:flowAmplitude", ov.iridescenceFlowAmplitude);
        readAttr(shader, "openremix:iridescence:flowScale", ov.iridescenceFlowScale);
        readAttr(shader, "openremix:iridescence:flowSpeed", ov.iridescenceFlowSpeed);
        readAttr(shader, "openremix:iridescence:structural", ov.iridescenceStructural);
      }

      // Subsurface Scattering
      const bool gotDisplaceIn = readAttr(shader, "inputs:displace_in", ov.displaceIn);
      const bool gotDisplaceOut = readAttr(shader, "inputs:displace_out", ov.displaceOut);
      if (gotDisplaceIn || gotDisplaceOut)
        ov.overrideDisplacement = true;

      const bool gotSssWeight = readAttr(shader, "openremix:subsurface:weight", ov.sssWeight);
      const bool gotSssProf = readAttr(shader, "inputs:subsurface_diffusion_profile", ov.sssDiffusionProfile);
      const bool gotSssDist = readAttr(shader, "inputs:subsurface_measurement_distance", ov.sssMeasurementDistance);
      if (gotSssWeight || gotSssProf || gotSssDist) {
        ov.overrideSubsurface = true;
        readVec3(shader, "inputs:subsurface_radius", ov.sssRadius);
        readAttr(shader, "inputs:subsurface_radius_scale", ov.sssRadiusScale);
        readAttr(shader, "inputs:subsurface_max_sample_radius", ov.sssMaxSampleRadius);
        readAttr(shader, "inputs:subsurface_volumetric_anisotropy", ov.sssAnisotropy);
        readVec3(shader, "inputs:subsurface_transmittance_color", ov.sssTransmittance);
        readVec3(shader, "inputs:subsurface_single_scattering_albedo", ov.sssSingleScatteringAlbedo);
      }

      return hasMarker || !ov.isIdentity();
    }
  } // namespace

  bool createEmptyModFile(const fs::path &modPath, double metersPerUnit, uint32_t upAxis, std::string *error) {
    try {
      std::error_code ec;
      if (modPath.has_parent_path())
        fs::create_directories(modPath.parent_path(), ec);
      if (ec) {
        if (error)
          *error = "Could not create mod directory: " + ec.message();
        return false;
      }

      auto layer = SdfLayer::CreateAnonymous("mod.usda");
      if (!layer) {
        if (error)
          *error = "Could not create USD layer";
        return false;
      }
      layer->SetField(SdfPath::AbsoluteRootPath(), TfToken("metersPerUnit"),
                      VtValue(metersPerUnit > 0.0 ? metersPerUnit : 0.01));
      layer->SetField(SdfPath::AbsoluteRootPath(), TfToken("upAxis"),
                      VtValue(TfToken(upAxis == 2 ? "Z" : "Y")));
      VtDictionary custom;
      custom["lightspeed_layer_type"] = VtValue(std::string("replacement"));
      layer->SetCustomLayerData(custom);
      SdfCreatePrimInLayer(layer, SdfPath("/RootNode/Looks"));

      const fs::path tmp = modPath.parent_path() / (modPath.stem().string() + ".partial" + modPath.extension().string());
      if (!layer->Export(utf8(tmp))) {
        if (error)
          *error = "Could not write " + utf8(modPath);
        return false;
      }
      fs::rename(tmp, modPath, ec);
      if (ec) {
        fs::remove(tmp, ec);
        if (error)
          *error = "Could not commit " + utf8(modPath);
        return false;
      }
      return true;
    } catch (const std::exception &e) {
      if (error)
        *error = e.what();
      return false;
    }
  }

  bool loadModMaterialOverrides(const std::string &modPath, scene::MaterialOverrideMap &out,
                                std::set<uint64_t> *editorOnlyHashes, std::string *error) {
    out.clear();
    if (editorOnlyHashes)
      editorOnlyHashes->clear();
    if (modPath.empty())
      return true;
    try {
      std::error_code ec;
      if (!fs::exists(utf8Path(modPath), ec))
        return true;
      auto layer = SdfLayer::OpenAsAnonymous(modPath);
      if (!layer) {
        if (error)
          *error = "Could not open " + modPath;
        return false;
      }
      const auto looks = layer->GetPrimAtPath(SdfPath("/RootNode/Looks"));
      if (!looks)
        return true;
      for (const auto &matPrim : looks->GetNameChildren()) {
        const uint64_t hash = capturedHash(matPrim->GetPath().GetString());
        if (!hash)
          continue;
        auto shader = matPrim->GetPrimAtPath(matPrim->GetPath().AppendChild(TfToken("Shader")));
        if (!shader)
          shader = matPrim;
        scene::MaterialOverride ov;
        if (readOverrideFromShader(shader, ov, fs::absolute(utf8Path(modPath)).parent_path())) {
          out[hash] = ov;
          if (editorOnlyHashes) {
            bool marker = false;
            if (readAttr(shader, "openremix:materialOverride", marker) && marker && !hasTextureInputs(shader))
              editorOnlyHashes->insert(hash);
          }
        }
      }
      return true;
    } catch (const std::exception &e) {
      if (error)
        *error = e.what();
      return false;
    }
  }

  bool saveModMaterialOverrides(const std::string &modPath, const scene::MaterialOverrideMap &overrides,
                                const std::set<uint64_t> &removedHashes, std::string *error) {
    if (modPath.empty()) {
      if (error)
        *error = "No target mod selected";
      return false;
    }
    try {
      auto layer = SdfLayer::FindOrOpen(modPath);
      if (!layer) {
        if (error)
          *error = "Could not open " + modPath;
        return false;
      }
      layer->Reload();

      auto removeForHash = [&](uint64_t hash) {
        const SdfPath matPath("/RootNode/Looks/mat_" + hexHash(hash));
        auto matPrim = layer->GetPrimAtPath(matPath);
        if (!matPrim)
          return;
        auto shader = layer->GetPrimAtPath(matPath.AppendChild(TfToken("Shader")));
        if (shader) {
          clearManagedAttrs(shader);
          if (shader->GetProperties().empty() && shader->GetNameChildren().empty())
            matPrim->RemoveNameChild(shader);
        }
        if (matPrim->GetProperties().empty() && matPrim->GetNameChildren().empty() && !matPrim->HasReferences()) {
          if (auto looks = layer->GetPrimAtPath(SdfPath("/RootNode/Looks")))
            looks->RemoveNameChild(matPrim);
        }
      };

      for (uint64_t hash : removedHashes)
        removeForHash(hash);

      for (const auto &[hash, ov] : overrides) {
        if (ov.isIdentity() && ov.enabled) {
          removeForHash(hash);
          continue;
        }
        const SdfPath shaderPath("/RootNode/Looks/mat_" + hexHash(hash) + "/Shader");
        SdfPrimSpecHandle shader = layer->GetPrimAtPath(shaderPath);
        if (!shader)
          shader = SdfCreatePrimInLayer(layer, shaderPath);
        if (!shader) {
          if (error)
            *error = "Could not create prim " + shaderPath.GetString();
          return false;
        }
        writeOverrideToShader(shader, ov, fs::absolute(utf8Path(modPath)).parent_path());
      }

      const fs::path target = utf8Path(modPath);
      const fs::path tmp = target.parent_path() / (target.stem().string() + ".partial" + target.extension().string());
      if (!layer->Export(utf8(tmp))) {
        if (error)
          *error = "Could not write " + modPath;
        return false;
      }
      std::error_code ec;
      fs::rename(tmp, target, ec);
      if (ec) {
        fs::remove(tmp, ec);
        if (error)
          *error = "Could not commit " + modPath;
        return false;
      }
      layer->Reload();
      return true;
    } catch (const std::exception &e) {
      if (error)
        *error = e.what();
      return false;
    }
  }
} // namespace remix::usd
