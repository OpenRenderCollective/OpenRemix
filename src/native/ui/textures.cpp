#include "api/imgui_compat.h"
#include "scene/material_overrides.h"
#include "ui/context.h"
#include "ui/tabs.h"
#include "ui/widgets.h"
#if REMIX_HAS_USD
#include "usd/mods.h"
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <cinttypes>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>

namespace {
  using remix::scene::MaterialOverride;
  using remix::scene::MaterialOverrideMap;
  using remix::scene::PickedSurface;

  // Renderer images shown as ImGui textures (ui::addTexture), by view.
  std::unordered_map<const void *, ImTextureID> s_descriptorCache;
  std::unordered_map<uint64_t, ImTextureData *> s_thumbnailCache;

  // Browser filter & selection state.
  char s_searchFilter[64] = {};
  int s_filterMode = 0; // 0: All, 1: Edited, 2: Hidden
  float s_thumbSize = 80.0f;
  uint64_t s_selectedHash = 0;
  bool s_scrollToSelected = false;
  bool s_texturesTabActiveThisFrame = false;

  // Material PBR editor state backed by the USD Mod system (mod.usda).
  struct MaterialEditorState {
    std::string targetMod;
    uint64_t syncedGeneration = 0;

    MaterialOverrideMap edits, saved;
    bool dirtySync = true;
    std::string status;

    // Viewport picking (always active while the Textures tab is open).
    float lastClickPos[2] = {-1e9f, -1e9f};
    std::vector<PickedSurface> lastHits;
    size_t lastHitIndex = 0;
    bool hasPickedMarker = false;
    PickedSurface pickedMarker{};

    void selectHash(uint64_t hash, bool scroll = false) {
      s_selectedHash = hash;
      if (scroll && hash != 0)
        s_scrollToSelected = true;
    }

    bool anyUnsaved() const { return edits != saved; }
    MaterialOverrideMap &currentEdits() { return edits; }
    const MaterialOverrideMap &currentEdits() const { return edits; }
    bool isEdited(uint64_t hash) const { return edits.find(hash) != edits.end(); }

#if REMIX_HAS_USD
    void followMods() {
      const std::string active = remix::usd::activeEditMod();
      const uint64_t gen = remix::usd::modMaterialGeneration();
      if (active != targetMod || (gen != syncedGeneration && !anyUnsaved())) {
        targetMod = active;
        syncedGeneration = gen;
        saved = active.empty() ? MaterialOverrideMap{} : remix::usd::modMaterialOverrides(active);
        edits = saved;
        dirtySync = true;
      }
    }

    void saveToMod() {
      if (targetMod.empty()) {
        status = "select or create a mod first (Capture -> Mods)";
        return;
      }
      const std::string err = remix::usd::saveModMaterialOverrides(targetMod, edits);
      if (err.empty()) {
        saved = edits;
        syncedGeneration = remix::usd::modMaterialGeneration();
        status = "saved " + std::to_string(edits.size()) + " material override(s) to mod \"" + targetMod +
                 "\" (mod.usda)";
      } else {
        status = "save failed: " + err;
      }
      dirtySync = true;
    }

    void reloadFromMod() {
      if (targetMod.empty()) {
        edits.clear();
        saved.clear();
      } else {
        saved = remix::usd::modMaterialOverrides(targetMod);
        edits = saved;
        status = "reloaded " + std::to_string(edits.size()) + " override(s) from mod \"" + targetMod + "\"";
      }
      syncedGeneration = remix::usd::modMaterialGeneration();
      dirtySync = true;
    }
#else
    MaterialOverrideMap effectiveNoUsd() const { return edits; }
#endif
  } s_editor;

  bool matchesSearch(uint64_t hash, const char *search) {
    if (!search || !*search)
      return true;
    char hexStr[32], decStr[32];
    std::snprintf(hexStr, sizeof(hexStr), "%016" PRIx64, hash);
    std::snprintf(decStr, sizeof(decStr), "%" PRIu64, hash);
    std::string needle(search);
    std::transform(needle.begin(), needle.end(), needle.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    if (needle.rfind("0x", 0) == 0)
      needle = needle.substr(2);
    return std::string(hexStr).find(needle) != std::string::npos ||
           std::string(decStr).find(needle) != std::string::npos;
  }

  struct ThumbnailImage {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> pixels; // RGBA8
  };

  ThumbnailImage extractThumbnail(const remix::scene::Texture &texture, uint32_t maxDimension = 128) {
    ThumbnailImage result;
    const auto &p = texture.pixels;

    // 1. Block compressed preview or released uncompressed preview
    if (p.compressed) {
      const auto &c = *p.compressed;
      if (c.previewWidth > 0 && c.previewHeight > 0 && !c.preview.empty()) {
        result.width = c.previewWidth;
        result.height = c.previewHeight;
        result.pixels = c.preview;
      }
    } else if (p.mips.empty() && p.previewWidth > 0 && p.previewHeight > 0 && !p.preview.empty()) {
      result.width = p.previewWidth;
      result.height = p.previewHeight;
      result.pixels = p.preview;
    }

    // 2. Decoded mips
    if (result.pixels.empty() && !p.mips.empty() && p.width > 0 && p.height > 0) {
      size_t chosenMip = 0;
      uint32_t curW = p.width, curH = p.height;
      for (size_t m = 0; m < p.mips.size(); ++m) {
        if (std::max(curW, curH) <= maxDimension) {
          chosenMip = m;
          break;
        }
        if (m + 1 < p.mips.size()) {
          curW = std::max(1u, curW / 2);
          curH = std::max(1u, curH / 2);
        }
      }

      const auto &source = p.mips[chosenMip];
      if (source.size() >= size_t(curW) * curH * 4) {
        uint32_t step = 1;
        while (std::max(curW, curH) > maxDimension * step) {
          step *= 2;
        }
        const uint32_t tw = std::max(1u, (curW + step - 1) / step);
        const uint32_t th = std::max(1u, (curH + step - 1) / step);
        result.width = tw;
        result.height = th;
        result.pixels.resize(size_t(tw) * th * 4);

        for (uint32_t y = 0; y < th; ++y) {
          for (uint32_t x = 0; x < tw; ++x) {
            const uint32_t sx = std::min(x * step, curW - 1);
            const uint32_t sy = std::min(y * step, curH - 1);
            const size_t srcIdx = (size_t(sy) * curW + sx) * 4;
            const size_t dstIdx = (size_t(y) * tw + x) * 4;
            std::memcpy(&result.pixels[dstIdx], &source[srcIdx], 4);
          }
        }
      }
    }

    // 3. HDR mips (linear float)
    if (result.pixels.empty() && !p.hdrMips.empty() && p.width > 0 && p.height > 0) {
      const auto &source = p.hdrMips[0];
      uint32_t step = 1;
      while (std::max(p.width, p.height) > maxDimension * step) {
        step *= 2;
      }
      const uint32_t tw = std::max(1u, (p.width + step - 1) / step);
      const uint32_t th = std::max(1u, (p.height + step - 1) / step);
      result.width = tw;
      result.height = th;
      result.pixels.resize(size_t(tw) * th * 4);

      for (uint32_t y = 0; y < th; ++y) {
        for (uint32_t x = 0; x < tw; ++x) {
          const uint32_t sx = std::min(x * step, p.width - 1);
          const uint32_t sy = std::min(y * step, p.height - 1);
          const size_t srcIdx = (size_t(sy) * p.width + sx) * 4;
          const size_t dstIdx = (size_t(y) * tw + x) * 4;
          for (int c = 0; c < 3; ++c) {
            result.pixels[dstIdx + c] = uint8_t(std::clamp(source[srcIdx + c], 0.0f, 1.0f) * 255.0f);
          }
          result.pixels[dstIdx + 3] = uint8_t(std::clamp(source[srcIdx + 3], 0.0f, 1.0f) * 255.0f);
        }
      }
    }

    // 4. Normal map reconstruction for two-channel textures
    if (!result.pixels.empty() && p.twoChannel) {
      for (size_t i = 0; i < result.pixels.size(); i += 4) {
        const float nx = (result.pixels[i] / 255.0f) * 2.0f - 1.0f;
        const float ny = (result.pixels[i + 1] / 255.0f) * 2.0f - 1.0f;
        const float nz = std::sqrt(std::max(0.0f, 1.0f - nx * nx - ny * ny));
        result.pixels[i + 2] = uint8_t(std::clamp((nz * 0.5f + 0.5f) * 255.0f, 0.0f, 255.0f));
        result.pixels[i + 3] = 255;
      }
    }

    return result;
  }

  ImTextureData *getOrCreateThumbnail(uint64_t hash, const remix::scene::Texture &texture) {
    if (!hash)
      return nullptr;
    auto it = s_thumbnailCache.find(hash);
    if (it != s_thumbnailCache.end())
      return it->second;

    auto thumb = extractThumbnail(texture);
    if (thumb.pixels.empty() || !thumb.width || !thumb.height) {
      s_thumbnailCache[hash] = nullptr;
      return nullptr;
    }

    auto *texData = new ImTextureData();
    texData->Create(ImTextureFormat_RGBA32, int(thumb.width), int(thumb.height));
    std::memcpy(texData->Pixels, thumb.pixels.data(), size_t(thumb.width) * thumb.height * 4);
    ImGui::RegisterUserTexture(texData);
    try {
      remix::ui::updateTexture(texData);
    } catch (...) {
      // The UI's descriptor pool is full: no thumbnail.
    }

    if (texData->Status == ImTextureStatus_OK && texData->TexID != ImTextureID_Invalid) {
      s_thumbnailCache[hash] = texData;
      return texData;
    }

    ImGui::UnregisterUserTexture(texData);
    delete texData;
    s_thumbnailCache[hash] = nullptr;
    return nullptr;
  }

  // A texture's picture for the UI: the renderer's own image, or a thumbnail of its pixels.
  // Empty when there is none, or the UI's descriptor pool is full.
  ImTextureRef thumbnailRef(const void *view, uint64_t hash, const remix::scene::Texture &texture) {
    if (view) {
      auto it = s_descriptorCache.find(view);
      if (it == s_descriptorCache.end()) {
        ImTextureID added = ImTextureID_Invalid;
        try {
          added = remix::ui::addTexture(view);
        } catch (...) {
          return {};
        }
        it = s_descriptorCache.emplace(view, added).first;
      }
      return it->second != ImTextureID_Invalid ? ImTextureRef(it->second) : ImTextureRef();
    }
    ImTextureData *thumb = getOrCreateThumbnail(hash, texture);
    return thumb && thumb->TexID != ImTextureID_Invalid ? thumb->GetTexRef() : ImTextureRef();
  }

  // Draws the Material PBR Editor controls for `hash`. Returns true if any edit was made.
  bool drawMaterialPbrControls(uint64_t hash, const std::shared_ptr<const remix::scene::Material> &baseMat,
                               size_t materialCount) {
    auto &scopeMap = s_editor.currentEdits();
    const bool existsInScope = scopeMap.find(hash) != scopeMap.end();
    MaterialOverride ov = existsInScope ? scopeMap[hash] : MaterialOverride{};
    bool changed = false;

    // --- Base material summary ---
    if (baseMat) {
      std::string maps;
      if (baseMat->normalTexture)
        maps += "Normal ";
      if (baseMat->roughnessTexture)
        maps += "Rough ";
      if (baseMat->metallicTexture)
        maps += "Metal ";
      if (baseMat->emissionTexture)
        maps += "Emissive ";
      if (baseMat->heightTexture)
        maps += "Height ";
      if (maps.empty())
        maps = "Albedo only";
      ImGui::TextDisabled("Base (%zu mat): %s | %s | Rough %.2f, Metal %.2f", materialCount,
                          baseMat->transmission ? "Translucent" : (baseMat->pbr ? "PBR Opaque" : "Diffuse"),
                          maps.c_str(), baseMat->roughness, baseMat->metallic);
      if (baseMat->transmission) {
        ImGui::TextDisabled("Base optics: IOR %.3f | Dist %.2f | %s", baseMat->refractiveIndex,
                            baseMat->transmittanceDistance,
                            baseMat->thinWallThickness > 0.f ? "Thin wall"
                                                             : (baseMat->fogBody ? "Water fog body" : "Thick body"));
      }
    } else {
      ImGui::TextDisabled("Base: no live material currently references this texture");
    }

    // --- Per-texture override toggle & reset ---
    if (existsInScope) {
      ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.35f, 1.0f), "Override authored in mod%s",
                         s_editor.targetMod.empty() ? "" : (" \"" + s_editor.targetMod + "\"").c_str());
    }

    if (remix::ui::Checkbox("Enable override", &ov.enabled))
      changed = true;
    if (ImGui::IsItemHovered())
      ImGui::SetTooltip("Temporarily disable this texture's override to compare with the original.");

    if (existsInScope) {
      ImGui::SameLine();
      if (ImGui::SmallButton("Reset texture")) {
        scopeMap.erase(hash);
        s_editor.dirtySync = true;
        return true;
      }
    }

    // --- Quick Material Presets ---
    ImGui::TextDisabled("Presets:");
    ImGui::SameLine();
    auto presetBtn = [&](const char *label, auto apply) {
      if (ImGui::SmallButton(label)) {
        apply();
        changed = true;
      }
      ImGui::SameLine();
    };
    presetBtn("Mirror", [&] {
      ov.surfaceMode = MaterialOverride::SurfaceMode::Opaque;
      ov.forcePbr = true;
      ov.roughnessScale = 0.f;
      ov.roughnessBias = 0.f;
      ov.metallicScale = 0.f;
      ov.metallicBias = 1.0f;
    });
    presetBtn("Chrome", [&] {
      ov.surfaceMode = MaterialOverride::SurfaceMode::Opaque;
      ov.forcePbr = true;
      ov.roughnessScale = 0.f;
      ov.roughnessBias = 0.08f;
      ov.metallicScale = 0.f;
      ov.metallicBias = 1.0f;
    });
    presetBtn("Wet", [&] {
      ov.forcePbr = true;
      ov.roughnessScale = 0.35f;
      ov.roughnessBias = 0.05f;
      ov.albedoScale = 0.78f;
    });
    presetBtn("Matte", [&] {
      ov.surfaceMode = MaterialOverride::SurfaceMode::Opaque;
      ov.forcePbr = true;
      ov.roughnessScale = 0.f;
      ov.roughnessBias = 0.95f;
      ov.metallicScale = 0.f;
      ov.metallicBias = 0.0f;
    });
    ImGui::NewLine();
    ImGui::Dummy(ImVec2(52.f, 0.f));
    ImGui::SameLine();
    presetBtn("Clear Glass", [&] {
      ov.surfaceMode = MaterialOverride::SurfaceMode::Translucent;
      ov.overrideRefractiveIndex = true;
      ov.refractiveIndex = 1.52f;
      ov.overrideTransmittanceColor = true;
      ov.transmittanceColor[0] = 0.96f;
      ov.transmittanceColor[1] = 0.99f;
      ov.transmittanceColor[2] = 0.98f;
      ov.overrideTransmittanceDistance = true;
      ov.transmittanceDistance = 1.f;
      ov.overrideThinWall = true;
      ov.thinWall = true;
      ov.thinWallThickness = 0.25f;
      ov.roughnessScale = 0.f;
      ov.roughnessBias = 0.02f;
      ov.metallicScale = 0.f;
      ov.metallicBias = 0.f;
    });
    presetBtn("Frosted Glass", [&] {
      ov.surfaceMode = MaterialOverride::SurfaceMode::Translucent;
      ov.overrideRefractiveIndex = true;
      ov.refractiveIndex = 1.52f;
      ov.overrideTransmittanceColor = true;
      ov.transmittanceColor[0] = 0.92f;
      ov.transmittanceColor[1] = 0.95f;
      ov.transmittanceColor[2] = 0.96f;
      ov.overrideTransmittanceDistance = true;
      ov.transmittanceDistance = 1.f;
      ov.overrideThinWall = true;
      ov.thinWall = true;
      ov.thinWallThickness = 0.5f;
      ov.roughnessScale = 0.f;
      ov.roughnessBias = 0.35f;
      ov.metallicScale = 0.f;
      ov.metallicBias = 0.f;
    });
    presetBtn("Water", [&] {
      ov.surfaceMode = MaterialOverride::SurfaceMode::Translucent;
      ov.overrideRefractiveIndex = true;
      ov.refractiveIndex = 1.333f;
      ov.overrideTransmittanceColor = true;
      ov.transmittanceColor[0] = 0.55f;
      ov.transmittanceColor[1] = 0.85f;
      ov.transmittanceColor[2] = 0.88f;
      ov.overrideTransmittanceDistance = true;
      ov.transmittanceDistance = 64.f;
      ov.overrideThinWall = true;
      ov.thinWall = false;
      ov.thinWallThickness = 0.f;
      ov.overrideFogBody = false;
      ov.roughnessScale = 0.f;
      ov.roughnessBias = 0.04f;
      ov.metallicScale = 0.f;
      ov.metallicBias = 0.f;
    });
    ImGui::NewLine();

    const bool effectiveTranslucent =
        ov.surfaceMode == MaterialOverride::SurfaceMode::Translucent ||
        (ov.surfaceMode == MaterialOverride::SurfaceMode::Keep && baseMat && baseMat->transmission);

    // 1. Albedo & Surface
    if (remix::ui::Panel panel{"Albedo & Surface", ImGuiTreeNodeFlags_DefaultOpen}) {
      if (effectiveTranslucent) {
        ImGui::TextDisabled("Transmissive surface: edit tint under Transparency & Refraction.");
      } else {
        changed |= remix::ui::ColorEdit3("Albedo tint", ov.albedoTint);
        changed |= remix::ui::SliderFloat("Albedo scale", &ov.albedoScale, 0.f, 3.f, "%.3f");
        if (ImGui::IsItemHovered())
          ImGui::SetTooltip("Multiplies albedo color (Ctrl+click to type values above 3).");
        changed |= remix::ui::SliderFloat("Albedo bias", &ov.albedoBias, -1.f, 1.f, "%.3f");
        if (ImGui::IsItemHovered())
          ImGui::SetTooltip("Additive offset applied to linear albedo after scaling.");
      }
      changed |= remix::ui::Checkbox("Force PBR shading", &ov.forcePbr);
      if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Promotes plain diffuse materials to EON+GGX PBR shading.\n"
                          "Enabled automatically whenever roughness, metallic, or optical settings are edited.");
      changed |= remix::ui::Checkbox("Override direct specular", &ov.overrideDirectSpecular);
      if (ov.overrideDirectSpecular) {
        ImGui::Indent();
        changed |= remix::ui::Checkbox("Suppress direct specular", &ov.suppressDirectSpecular);
        ImGui::Unindent();
      }
    }

    // 2. Roughness & Metallic
    if (remix::ui::Panel panel{"Roughness & Metallic", ImGuiTreeNodeFlags_DefaultOpen}) {
      changed |= remix::ui::SliderFloat("Roughness scale", &ov.roughnessScale, 0.f, 3.f, "%.3f");
      if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Multiplies map or constant roughness.\n"
                          "Tip: set Scale = 0 to use Bias as a flat constant roughness.");
      changed |= remix::ui::SliderFloat("Roughness bias", &ov.roughnessBias, -1.f, 1.f, "%.3f");
      if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Added to roughness after scaling, clamped to [0, 1].");
      changed |= remix::ui::Checkbox("Override roughness blur", &ov.overridePbrBlur);
      if (ov.overridePbrBlur) {
        ImGui::Indent();
        changed |= remix::ui::SliderFloat("Roughness min LOD", &ov.pbrBlur, 0.f, 15.f, "%.2f mip");
        ImGui::Unindent();
      }

      ImGui::Spacing();
      changed |= remix::ui::SliderFloat("Metallic scale", &ov.metallicScale, 0.f, 3.f, "%.3f");
      if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Multiplies map or constant metallicness.\n"
                          "Tip: set Scale = 0 to use Bias as a flat constant metallic value.");
      changed |= remix::ui::SliderFloat("Metallic bias", &ov.metallicBias, -1.f, 1.f, "%.3f");
      if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Added to metallicness after scaling, clamped to [0, 1].");
      changed |= remix::ui::Checkbox("Override metal color", &ov.overrideMetalColor);
      if (ov.overrideMetalColor) {
        ImGui::Indent();
        changed |= remix::ui::ColorEdit3("Metal color (F0)", ov.metalColor);
        ImGui::Unindent();
      }
    }

    // 3. Normal Map
    if (remix::ui::Panel panel{"Hex Tiling", ov.overrideHexTiling ? ImGuiTreeNodeFlags_DefaultOpen : 0}) {
      changed |= remix::ui::Checkbox("Override hex tiling", &ov.overrideHexTiling);
      if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Hides the repetition of a tiled ground, rock or water texture.\n"
                          "Not for bricks, planks or anything with lines that must go on.");
      if (ov.overrideHexTiling) {
        ImGui::Indent();
        changed |= remix::ui::SliderFloat("Cell size", &ov.hexTiling.cellSize, 0.f, 4.f, "%.2f repeats");
        if (ImGui::IsItemHovered())
          ImGui::SetTooltip("Smaller hides more, larger keeps big shapes whole. 0: off.");
        changed |= remix::ui::SliderFloat("Border sharpness", &ov.hexTiling.sharpness, 1.f, 64.f, "%.0f");
        changed |= remix::ui::SliderFloat("Height at borders", &ov.hexTiling.heightInfluence, 0.f, 62.f, "%.0f");
        if (ImGui::IsItemHovered())
          ImGui::SetTooltip("How much a displaced material's height map decides which cell shows at a border.");
        changed |= remix::ui::Checkbox("Turn cells", &ov.hexTiling.rotate);
        if (ImGui::IsItemHovered())
          ImGui::SetTooltip("Only for textures without a direction (no ripples, no painted shadows).");
        ImGui::Unindent();
      }
    }

    if (remix::ui::Panel panel{"Normal Map", ImGuiTreeNodeFlags_DefaultOpen}) {
      if (baseMat && !baseMat->normalTexture)
        ImGui::TextDisabled("Base material has no normal map (settings apply if a normal map is present).");
      changed |= remix::ui::SliderFloat("Normal strength", &ov.normalStrength, 0.f, 4.f, "%.2f");
      if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Scales tangent-space normal XY slope (0 = flat, 1 = original, >1 = stronger relief).");
      changed |= remix::ui::Checkbox("Flip normal Y (DX/GL)", &ov.flipNormalY);
      if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Swaps DirectX and OpenGL green channel handedness on tangent-space normal maps.");
    }

    // 4. Transparency & Refraction
    const ImGuiTreeNodeFlags transFlags =
        (effectiveTranslucent || ov.surfaceMode != MaterialOverride::SurfaceMode::Keep || ov.overrideOpacity ||
         ov.overrideAlphaTest || ov.overrideBlendType)
            ? ImGuiTreeNodeFlags_DefaultOpen
            : 0;
    if (remix::ui::Panel panel{"Transparency & Refraction", transFlags}) {
      int mode = int(ov.surfaceMode);
      if (remix::ui::Combo("Surface mode", &mode, "Keep original\0Opaque\0Translucent (Glass / Water)\0")) {
        ov.surfaceMode = MaterialOverride::SurfaceMode(mode);
        changed = true;
      }

      if (effectiveTranslucent) {
        ImGui::TextDisabled("IOR:");
        ImGui::SameLine();
        auto iorBtn = [&](const char *label, float v) {
          if (ImGui::SmallButton(label)) {
            ov.overrideRefractiveIndex = true;
            ov.refractiveIndex = v;
            changed = true;
          }
          ImGui::SameLine();
        };
        iorBtn("Air 1.0", 1.0f);
        iorBtn("Water 1.33", 1.333f);
        iorBtn("Glass 1.5", 1.5f);
        iorBtn("Diamond 2.42", 2.42f);
        ImGui::NewLine();

        changed |= remix::ui::Checkbox("Override IOR", &ov.overrideRefractiveIndex);
        if (ov.overrideRefractiveIndex) {
          ImGui::Indent();
          changed |= remix::ui::SliderFloat("Refractive index", &ov.refractiveIndex, 1.f, 2.6f, "%.3f");
          ImGui::Unindent();
        }

        changed |= remix::ui::Checkbox("Override transmittance color", &ov.overrideTransmittanceColor);
        if (ov.overrideTransmittanceColor) {
          ImGui::Indent();
          changed |= remix::ui::ColorEdit3("Transmittance color", ov.transmittanceColor);
          ImGui::Unindent();
        }

        changed |= remix::ui::Checkbox("Override absorption distance", &ov.overrideTransmittanceDistance);
        if (ov.overrideTransmittanceDistance) {
          ImGui::Indent();
          changed |= remix::ui::DragFloat("Measurement distance", &ov.transmittanceDistance, 0.05f, 0.001f, 1000.f,
                                          "%.3f");
          if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Distance over which light attenuates to the transmittance color.");
          ImGui::Unindent();
        }

        changed |= remix::ui::Checkbox("Override thin wall", &ov.overrideThinWall);
        if (ov.overrideThinWall) {
          ImGui::Indent();
          changed |= remix::ui::Checkbox("Thin wall sheet (glass pane)", &ov.thinWall);
          if (ImGui::IsItemHovered())
            ImGui::SetTooltip("On: thin dielectric sheet (window glass).\n"
                              "Off: thick refractive volume (water / solid glass body).");
          if (ov.thinWall) {
            changed |= remix::ui::DragFloat("Wall thickness", &ov.thinWallThickness, 0.02f, 0.001f, 100.f, "%.3f");
          }
          ImGui::Unindent();
        }

        const bool effectiveThinWall =
            ov.overrideThinWall ? ov.thinWall : (baseMat && baseMat->thinWallThickness > 0.f);
        if (!effectiveThinWall) {
          changed |= remix::ui::Checkbox("Override water fog body", &ov.overrideFogBody);
          if (ov.overrideFogBody) {
            ImGui::Indent();
            changed |= remix::ui::Checkbox("Linear water fog", &ov.fogBody);
            if (ov.fogBody) {
              changed |= remix::ui::DragFloat("Fog start", &ov.fogStart, 1.f, -1000.f, 10000.f, "%.1f");
              changed |= remix::ui::DragFloat("Fog end", &ov.fogEnd, 1.f, 0.1f, 10000.f, "%.1f");
              changed |= remix::ui::ColorEdit3("Refract tint", ov.refractTint);
            }
            ImGui::Unindent();
          }
        }

        changed |= remix::ui::Checkbox("Override caustics", &ov.overrideCaustics);
        if (ov.overrideCaustics) {
          ImGui::Indent();
          changed |= remix::ui::Checkbox("Generate caustics", &ov.caustics);
          ImGui::Unindent();
        }
      } else {
        changed |= remix::ui::Checkbox("Override opacity", &ov.overrideOpacity);
        if (ov.overrideOpacity) {
          ImGui::Indent();
          changed |= remix::ui::SliderFloat("Opacity", &ov.opacity, 0.f, 1.f, "%.3f");
          ImGui::Unindent();
        }

        changed |= remix::ui::Checkbox("Override alpha test", &ov.overrideAlphaTest);
        if (ov.overrideAlphaTest) {
          ImGui::Indent();
          int cmp = int(ov.alphaTestCompare);
          if (remix::ui::Combo("Alpha compare", &cmp,
                               "Never\0Less\0Equal\0Less or Equal\0Greater\0Not Equal\0Greater or Equal\0Always\0")) {
            ov.alphaTestCompare = uint32_t(cmp);
            changed = true;
          }
          changed |= remix::ui::SliderFloat("Alpha reference", &ov.alphaTestReference, 0.f, 1.f, "%.3f");
          ImGui::Unindent();
        }

        changed |= remix::ui::Checkbox("Override blend mode", &ov.overrideBlendType);
        if (ov.overrideBlendType) {
          ImGui::Indent();
          changed |= remix::ui::Combo("Blend type", &ov.blendType,
                                      "Alpha\0Alpha Emissive\0Reverse Alpha Emissive\0Color\0Color Emissive\0"
                                      "Reverse Color Emissive\0Emissive\0Multiplicative\0Double Multiplicative\0"
                                      "Reverse Alpha\0Reverse Color\0");
          changed |= remix::ui::Checkbox("Inverted blend", &ov.invertedBlend);
          ImGui::Unindent();
        }
      }
    }

    // 5. Emission & Self-Illumination
    const ImGuiTreeNodeFlags emissiveFlags =
        (ov.overrideEmission || ov.overrideSelfIllumination) ? ImGuiTreeNodeFlags_DefaultOpen : 0;
    if (remix::ui::Panel panel{"Emission & Self-Illumination", emissiveFlags}) {
      changed |= remix::ui::Checkbox("Override emission", &ov.overrideEmission);
      if (ov.overrideEmission) {
        ImGui::Indent();
        changed |= remix::ui::ColorEdit3("Emissive color", ov.emissiveColor);
        changed |= remix::ui::DragFloat("Emissive intensity", &ov.emissiveIntensity, 0.05f, 0.f, 1000.f, "%.2f");
        if (ImGui::IsItemHovered())
          ImGui::SetTooltip("Linear drag (Ctrl+click to type larger values).");
        changed |= remix::ui::Checkbox("Suppress emitted light", &ov.suppressEmissionLight);
        if (ImGui::IsItemHovered())
          ImGui::SetTooltip("Keeps the glowing appearance without casting path-traced area light into the scene.");
        ImGui::Unindent();
      }
      if (!effectiveTranslucent) {
        changed |= remix::ui::Checkbox("Override self-illumination", &ov.overrideSelfIllumination);
        if (ov.overrideSelfIllumination) {
          ImGui::Indent();
          int mode = int(ov.selfIllumination);
          if (remix::ui::Combo("Self-illum mode", &mode,
                               "Off\0Whole surface (Unlit)\0Albedo alpha mask\0Emissive alpha mask\0")) {
            ov.selfIllumination = uint8_t(mode);
            changed = true;
          }
          if (ov.selfIllumination != 0)
            changed |= remix::ui::DragFloat("Mask scale", &ov.selfIlluminationScale, 0.02f, 0.01f, 20.f, "%.2f");
          ImGui::Unindent();
        }
      }
    }

    // 6. Iridescence (Thin Film)
    const ImGuiTreeNodeFlags filmFlags = ov.overrideIridescence ? ImGuiTreeNodeFlags_DefaultOpen : 0;
    if (remix::ui::Panel panel{"Iridescence (Thin Film)", filmFlags}) {
      changed |= remix::ui::Checkbox("Override thin film", &ov.overrideIridescence);
      if (ov.overrideIridescence) {
        ImGui::Indent();
        changed |= remix::ui::SliderFloat("Film strength", &ov.iridescenceStrength, 0.f, 1.f, "%.2f");
        changed |= remix::ui::SliderFloat("Film IOR", &ov.iridescenceIor, 1.f, 3.f, "%.2f");
        changed |= remix::ui::SliderFloat("Thickness (nm)", &ov.iridescenceThickness, 0.f, 2000.f, "%.0f nm");
        changed |= remix::ui::Checkbox("Thickness from alpha", &ov.iridescenceFromAlpha);
        changed |= remix::ui::SliderFloat("Structural color", &ov.iridescenceStructural, 0.f, 1.f, "%.2f");
        changed |= remix::ui::DragFloat("Flow amplitude", &ov.iridescenceFlowAmplitude, 2.f, 0.f, 2000.f, "%.0f nm");
        if (ov.iridescenceFlowAmplitude > 0.f) {
          changed |= remix::ui::DragFloat("Flow scale", &ov.iridescenceFlowScale, 0.05f, 0.01f, 100.f, "%.2f");
          changed |= remix::ui::DragFloat("Flow speed", &ov.iridescenceFlowSpeed, 0.02f, -10.f, 10.f, "%.2f");
        }
        ImGui::Unindent();
      }
    }

    // OpenPBR's layers over the surface (on a translucent one: its coat, fuzz and transmission).
    {
      const ImGuiTreeNodeFlags layerFlags = ov.overrideLayers ? ImGuiTreeNodeFlags_DefaultOpen : 0;
      if (remix::ui::Panel panel{"Layers (OpenPBR)", layerFlags}) {
        changed |= remix::ui::Checkbox("Override layers", &ov.overrideLayers);
        if (ov.overrideLayers) {
          auto &l = ov.layers;
          ImGui::Indent();
          ImGui::SeparatorText("Base");
          changed |= remix::ui::SliderFloat("Base weight", &l.baseWeight, 0.f, 1.f, "%.2f");
          changed |= remix::ui::SliderFloat("Diffuse roughness", &l.diffuseRoughness, 0.f, 1.f, "%.2f");
          ImGui::SeparatorText("Specular");
          changed |= remix::ui::SliderFloat("Specular weight", &l.specularWeight, 0.f, 2.f, "%.2f");
          changed |= remix::ui::ColorEdit3("Specular color", l.specularColor);
          if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Tints a dielectric's reflection; on a metal, the tint near grazing angles.");
          changed |= remix::ui::SliderFloat("Specular IOR", &l.specularIor, 1.f, 3.f, "%.2f");
          changed |= remix::ui::SliderFloat("Anisotropy", &l.anisotropy, 0.f, 1.f, "%.2f");
          if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Reflections rougher along the tangent than across it (path tracer).");
          if (l.anisotropy > 0.f || (l.coatWeight > 0.f && l.coatAnisotropy > 0.f)) {
            changed |= remix::ui::SliderFloat("Tangent rotation", &l.tangentRotation, 0.f, 1.f, "%.3f");
            if (ImGui::IsItemHovered())
              ImGui::SetTooltip("Turns the tangent (texture U, or the tangent map's direction) about the normal:\n"
                                "0.25 is a quarter turn. The coat's anisotropy follows it too.");
          }
          if (l.coatWeight > 0.f && l.coatAnisotropy > 0.f) {
            changed |= remix::ui::SliderFloat("Coat tangent rotation", &l.coatTangentRotation, 0.f, 1.f, "%.3f");
            if (ImGui::IsItemHovered())
              ImGui::SetTooltip("Turns the coat's own tangent (the coat tangent map's direction, else the base's\n"
                                "tangent) about the coat's normal.");
          }
          ImGui::SeparatorText("Coat");
          changed |= remix::ui::SliderFloat("Coat weight", &l.coatWeight, 0.f, 1.f, "%.2f");
          if (l.coatWeight > 0.f) {
            changed |= remix::ui::ColorEdit3("Coat color", l.coatColor);
            changed |= remix::ui::SliderFloat("Coat roughness", &l.coatRoughness, 0.f, 1.f, "%.2f");
            changed |= remix::ui::SliderFloat("Coat anisotropy", &l.coatAnisotropy, 0.f, 1.f, "%.2f");
            changed |= remix::ui::SliderFloat("Coat IOR", &l.coatIor, 1.f, 3.f, "%.2f");
            changed |= remix::ui::SliderFloat("Coat darkening", &l.coatDarkening, 0.f, 1.f, "%.2f");
          }
          ImGui::SeparatorText("Fuzz");
          changed |= remix::ui::SliderFloat("Fuzz weight", &l.fuzzWeight, 0.f, 1.f, "%.2f");
          if (l.fuzzWeight > 0.f) {
            changed |= remix::ui::ColorEdit3("Fuzz color", l.fuzzColor);
            changed |= remix::ui::SliderFloat("Fuzz roughness", &l.fuzzRoughness, 0.f, 1.f, "%.2f");
          }
          if (effectiveTranslucent) {
            ImGui::SeparatorText("Transmission");
            changed |= remix::ui::SliderFloat("Transmission weight", &l.transmissionWeight, 0.f, 1.f, "%.2f");
            if (ImGui::IsItemHovered())
              ImGui::SetTooltip("The share of the surface that transmits; the rest is opaque, of the base colour.");
            if (l.transmissionWeight < 1.f)
              changed |= remix::ui::ColorEdit3("Base color", l.baseColor);
            changed |= remix::ui::ColorEdit3("Scatter", l.scatter);
            if (ImGui::IsItemHovered())
              ImGui::SetTooltip("The body's scattering over its transmittance distance: a murky body, lit in this\n"
                                "colour's light. Bodies only (not thin walls or fog bodies).");
            if (l.scatter[0] > 0.f || l.scatter[1] > 0.f || l.scatter[2] > 0.f) {
              changed |= remix::ui::SliderFloat("Scatter anisotropy", &l.scatterAnisotropy, -.95f, .95f, "%.2f");
              if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Above 0 the body scatters light on along its way (it glows lit from behind);\n"
                                  "below, back toward where it came from.");
            }
            changed |= remix::ui::SliderFloat("Dispersion", &l.dispersionScale, 0.f, 1.f, "%.2f");
            if (l.dispersionScale > 0.f)
              changed |= remix::ui::SliderFloat("Abbe number", &l.dispersionAbbe, 5.f, 90.f, "%.0f");
          }
          ImGui::SeparatorText("Maps");
          const auto mapField = [&](const char *label, std::string &map, const char *tip) {
            std::array<char, 512> text{};
            std::snprintf(text.data(), text.size(), "%s", map.c_str());
            if (remix::ui::InputText(label, text.data(), text.size(), ImGuiInputTextFlags_EnterReturnsTrue)) {
              // Explorer's "Copy as path" quotes the path.
              std::string entered = text.data();
              const auto first = entered.find_first_not_of(" \t\"");
              const auto last = entered.find_last_not_of(" \t\"");
              entered = first == std::string::npos ? std::string{} : entered.substr(first, last - first + 1);
              if (entered != map) {
                map = std::move(entered);
                changed = true;
              }
            }
            if (ImGui::IsItemHovered())
              ImGui::SetTooltip("%s\nA PNG, JPEG, TGA, BMP or DDS file's full path, or 0x and the hash of a game\n"
                                "texture; applied on Enter. Empty: the material's own map, if it has one.",
                                tip);
            if (map.empty() || (map.size() > 2 && map[0] == '0' && (map[1] == 'x' || map[1] == 'X')))
              return;
            std::error_code ec;
            if (!std::filesystem::is_regular_file(std::filesystem::path(std::u8string(map.begin(), map.end())), ec))
              ImGui::TextDisabled("File not found.");
          };
          mapField("Weight map", ov.layerWeightMap,
                   "Red scales coat weight, green fuzz weight, alpha base weight; blue is not read.");
          mapField("Tint map", ov.layerTintMap, "Colour scales fuzz colour, alpha scales coat roughness.");
          mapField("Specular map", ov.layerSpecularMap, "Colour scales specular colour, alpha scales specular weight.");
          mapField("Coat map", ov.layerCoatMap, "Colour scales coat colour, alpha scales coat anisotropy.");
          mapField("Roughness map", ov.layerRoughnessMap,
                   "Red scales diffuse roughness, green fuzz roughness, blue anisotropy.");
          mapField("Coat normal map", ov.layerCoatNormalMap,
                   "The coat's own normal map, read as the material's normal map is. Empty: a smooth\n"
                   "coat, whatever the base's normal map (give that map here for a coat that follows it).");
          mapField("Tangent map", ov.layerTangentMap,
                   "The anisotropy's direction in the texture's plane: red along U, green along V, 0.5 is zero.");
          mapField("Coat tangent map", ov.layerCoatTangentMap,
                   "The coat's own anisotropy direction, read as the tangent map is. Empty: the base's tangent.");
          mapField("Index map", ov.layerIndexMap,
                   "Red scales specular IOR above 1, green coat IOR above 1, blue coat darkening.");
          if (effectiveTranslucent) {
            mapField("Transmission map", ov.layerTransmissionMap,
                     "Red scales transmission weight, green dispersion.");
            mapField("Scatter map", ov.layerScatterMap, "Colour scales the body's scattering.");
          }
          ImGui::Unindent();
        }
      }
    }

    // 7. Subsurface Scattering (a glass's: with OpenPBR's layers, of its share that does not transmit)
    if (!effectiveTranslucent || ov.overrideLayers) {
      const ImGuiTreeNodeFlags sssFlags = ov.overrideSubsurface ? ImGuiTreeNodeFlags_DefaultOpen : 0;
      if (remix::ui::Panel panel{"Subsurface Scattering", sssFlags}) {
        if (remix::ui::Checkbox("Override subsurface", &ov.overrideSubsurface)) {
          changed = true;
          if (ov.overrideSubsurface && ov.sssWeight <= 0.f)
            ov.sssWeight = 1.f;
        }
        if (ov.overrideSubsurface) {
          ImGui::Indent();
          changed |= remix::ui::SliderFloat("SSS weight", &ov.sssWeight, 0.f, 1.f, "%.2f");
          if (remix::ui::Checkbox("Diffusion profile", &ov.sssDiffusionProfile)) {
            changed = true;
            if (!ov.sssDiffusionProfile && ov.sssTransmittance[0] >= 0.9999f && ov.sssTransmittance[1] >= 0.9999f &&
                ov.sssTransmittance[2] >= 0.9999f) {
              ov.sssTransmittance[0] = ov.sssTransmittance[1] = ov.sssTransmittance[2] = 0.5f;
            }
          }
          if (ov.sssDiffusionProfile) {
            changed |= remix::ui::ColorEdit3("Scattering radius", ov.sssRadius);
            changed |= remix::ui::DragFloat("Radius scale", &ov.sssRadiusScale, 2.f, 0.f, 5000.f, "%.1f");
            if (ImGui::IsItemHovered())
              ImGui::SetTooltip("Scales the scattering mean free path (100 = 1 cm at radius 1.0).");
            changed |= remix::ui::SliderFloat("Max sample radius", &ov.sssMaxSampleRadius, 0.005f, 1.f, "%.3f m");
            changed |= remix::ui::ColorEdit3("SSS transmittance", ov.sssTransmittance);
          } else {
            changed |= remix::ui::ColorEdit3("SSS transmittance", ov.sssTransmittance);
            changed |= remix::ui::DragFloat("SSS distance", &ov.sssMeasurementDistance, 0.05f, 0.001f, 100.f, "%.3f");
            changed |= remix::ui::ColorEdit3("Single scatter albedo", ov.sssSingleScatteringAlbedo);
          }
          changed |= remix::ui::SliderFloat("Anisotropy", &ov.sssAnisotropy, -0.9f, 0.9f, "%.2f");
          ImGui::Unindent();
        }
      }
    }

    // 8. Height-map displacement: only for materials that have a height map.
    if (!effectiveTranslucent && baseMat && baseMat->heightTexture) {
      const ImGuiTreeNodeFlags displacementFlags = ov.overrideDisplacement ? ImGuiTreeNodeFlags_DefaultOpen : 0;
      if (remix::ui::Panel panel{"Height-Map Displacement", displacementFlags}) {
        if (remix::ui::Checkbox("Override relief depth", &ov.overrideDisplacement)) {
          changed = true;
          if (ov.overrideDisplacement) {
            ov.displaceIn = baseMat->displaceIn;
            ov.displaceOut = baseMat->displaceOut;
          }
        }
        if (ov.overrideDisplacement) {
          ImGui::Indent();
          changed |= remix::ui::DragFloat("Depth below the surface", &ov.displaceIn, 0.005f, 0.f, 65504.f, "%.3f");
          if (ImGui::IsItemHovered())
            ImGui::SetTooltip("How deep the relief goes below the mesh, in texture widths (displace_in).");
          changed |= remix::ui::DragFloat("Depth above the surface", &ov.displaceOut, 0.005f, 0.f, 65504.f, "%.3f");
          if (ImGui::IsItemHovered())
            ImGui::SetTooltip("How far the relief rises above the mesh, in texture widths (displace_out).");
          ImGui::Unindent();
        }
      }
    }

    if (changed) {
      if (ov.isIdentity())
        scopeMap.erase(hash);
      else
        scopeMap[hash] = ov;
      s_editor.dirtySync = true;
    }
    return changed;
  }
} // namespace

namespace remix::ui {
  void resetTextureUiCache() {
    for (auto &[hash, texData] : s_thumbnailCache) {
      if (texData) {
        texData->UnusedFrames = 100;
        texData->SetStatus(ImTextureStatus_WantDestroy);
        remix::ui::updateTexture(texData);
        ImGui::UnregisterUserTexture(texData);
        delete texData;
      }
    }
    s_thumbnailCache.clear();
    for (auto &[view, texture] : s_descriptorCache)
      removeTexture(texture);
    s_descriptorCache.clear();
  }
} // namespace remix::ui

namespace remix {
  void RemixNativeRuntime::syncMaterialEditorOverrides() {
#if REMIX_HAS_USD
    s_editor.followMods();
    if (s_editor.dirtySync) {
      usd::setMaterialEditorPreview(s_editor.targetMod, s_editor.edits,
                                    !s_editor.targetMod.empty() && s_editor.anyUnsaved());
      s_editor.dirtySync = false;
    }
#else
    if (s_editor.dirtySync) {
      m_raster.syncMaterialOverrides(s_editor.effectiveNoUsd());
      s_editor.dirtySync = false;
    }
#endif
  }

  void RemixNativeRuntime::drawTexturePickerOverlay() {
    const bool texturesTabOpen = s_texturesTabActiveThisFrame;
    s_texturesTabActiveThisFrame = false;
    const bool active = texturesTabOpen && m_uiState != REMIXAPI_UI_STATE_NONE;
    // Always outline the selected material with a cursor-colored halo while in the Textures tab.
    m_raster.setSelectedTextureHalo(active ? s_selectedHash : 0);
    // Viewport picking is always enabled while the Textures tab is open.
    if (!active)
      return;
    const auto &io = ImGui::GetIO();
    if (!(io.DisplaySize.x > 0.f && io.DisplaySize.y > 0.f))
      return;

    auto *drawList = ImGui::GetBackgroundDrawList();

    // Handle viewport click only when the mouse is completely off the ImGui UI.
    const bool overUi = io.WantCaptureMouse ||
                        ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow | ImGuiHoveredFlags_AllowWhenBlockedByPopup |
                                               ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) ||
                        ImGui::IsAnyItemHovered() || ImGui::IsAnyItemActive();

    if (!overUi) {
      const ImVec2 mp = io.MousePos;
      const uint32_t crossCol = 0xE040E8FFu;
      drawList->AddCircle(mp, 7.f, 0xA0000000u, 16, 2.5f);
      drawList->AddCircle(mp, 7.f, crossCol, 16, 1.25f);
      drawList->AddLine(ImVec2(mp.x - 12.f, mp.y), ImVec2(mp.x - 4.f, mp.y), crossCol, 1.25f);
      drawList->AddLine(ImVec2(mp.x + 4.f, mp.y), ImVec2(mp.x + 12.f, mp.y), crossCol, 1.25f);
      drawList->AddLine(ImVec2(mp.x, mp.y - 12.f), ImVec2(mp.x, mp.y - 4.f), crossCol, 1.25f);
      drawList->AddLine(ImVec2(mp.x, mp.y + 4.f), ImVec2(mp.x, mp.y + 12.f), crossCol, 1.25f);
    }

    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !overUi) {
      const float mx = io.MousePos.x;
      const float my = io.MousePos.y;
      const float distFromLast = std::hypot(mx - s_editor.lastClickPos[0], my - s_editor.lastClickPos[1]);
      if (distFromLast <= 4.f && s_editor.lastHits.size() > 1) {
        s_editor.lastHitIndex = (s_editor.lastHitIndex + 1) % s_editor.lastHits.size();
      } else {
        const float ndcX = (mx / io.DisplaySize.x) * 2.f - 1.f;
        const float ndcY = (my / io.DisplaySize.y) * 2.f - 1.f;
        s_editor.lastHits = renderer().pickSurfacesAt(ndcX, ndcY);
        s_editor.lastHitIndex = 0;
        s_editor.lastClickPos[0] = mx;
        s_editor.lastClickPos[1] = my;
      }

      if (!s_editor.lastHits.empty()) {
        const auto &hit = s_editor.lastHits[s_editor.lastHitIndex];
        s_editor.selectHash(hit.textureHash, true);
        s_editor.pickedMarker = hit;
        s_editor.hasPickedMarker = true;
        char buf[160];
        std::snprintf(buf, sizeof(buf), "Picked 0x%016" PRIX64 " (layer %zu/%zu, dist %.1f%s)", hit.textureHash,
                      s_editor.lastHitIndex + 1, s_editor.lastHits.size(), hit.distance,
                      hit.translucent ? ", translucent" : "");
        s_editor.status = buf;
      } else {
        s_editor.hasPickedMarker = false;
        s_editor.status = "No pickable surface under cursor";
      }
    }

    // Draw projected world marker for the last picked hit.
    if (s_editor.hasPickedMarker && renderer().cameraValid()) {
      const auto &m = renderer().camera();
      const float *p = s_editor.pickedMarker.position;
      const float x = m[0] * p[0] + m[4] * p[1] + m[8] * p[2] + m[12];
      const float py = m[1] * p[0] + m[5] * p[1] + m[9] * p[2] + m[13];
      const float w = m[3] * p[0] + m[7] * p[1] + m[11] * p[2] + m[15];
      if (w > 1e-4f) {
        const float sx = (x / w * 0.5f + 0.5f) * io.DisplaySize.x;
        const float sy = (py / w * 0.5f + 0.5f) * io.DisplaySize.y;
        if (sx >= -32.f && sy >= -32.f && sx <= io.DisplaySize.x + 32.f && sy <= io.DisplaySize.y + 32.f) {
          const uint32_t col = s_editor.pickedMarker.textureHash == s_selectedHash ? 0xFF00E0FFu : 0xCCFFFFFFu;
          drawList->AddCircle(ImVec2(sx, sy), 10.f, 0xCC000000u, 24, 3.5f);
          drawList->AddCircle(ImVec2(sx, sy), 10.f, col, 24, 2.f);
          drawList->AddLine(ImVec2(sx - 15.f, sy), ImVec2(sx - 5.f, sy), col, 1.5f);
          drawList->AddLine(ImVec2(sx + 5.f, sy), ImVec2(sx + 15.f, sy), col, 1.5f);
          drawList->AddLine(ImVec2(sx, sy - 15.f), ImVec2(sx, sy - 5.f), col, 1.5f);
          drawList->AddLine(ImVec2(sx, sy + 5.f), ImVec2(sx, sy + 15.f), col, 1.5f);
          char label[64];
          std::snprintf(label, sizeof(label), "0x%016" PRIX64, s_editor.pickedMarker.textureHash);
          drawList->AddText(ImVec2(sx + 15.f, sy - 6.f), 0xFF000000u, label);
          drawList->AddText(ImVec2(sx + 14.f, sy - 7.f), col, label);
        }
      }
    }
  }

  void RemixNativeRuntime::drawTexturesTab([[maybe_unused]] config::Settings &settings) {
    s_texturesTabActiveThisFrame = true;
    syncMaterialEditorOverrides();

    const auto &allTextures = textures();
    const auto &allPaths = texturePaths();

    struct TextureItem {
      uint64_t hash = 0;
      std::shared_ptr<scene::Texture> texture;
      bool edited = false;
      bool hidden = false;
    };

    std::vector<TextureItem> items;
    items.reserve(allTextures.size() + allPaths.size());

    std::unordered_map<uint64_t, std::shared_ptr<scene::Texture>> combined;
    for (const auto &[keyHash, tex] : allTextures) {
      if (tex)
        combined[tex->getHash()] = tex;
    }
    for (const auto &[path, weakTex] : allPaths) {
      if (auto tex = weakTex.lock()) {
        const uint64_t h = tex->getHash();
        if (h && combined.find(h) == combined.end())
          combined[h] = std::move(tex);
      }
    }
    // Include materials keyed by sourceHash that lack a standalone albedo
    // entry (e.g. water bodies, refract glass), using their normal map as
    // the preview texture when present.
    for (const auto &[handle, mat] : m_raster.materials()) {
      if (!mat || !mat->sourceHash || combined.find(mat->sourceHash) != combined.end())
        continue;
      if (mat->texture)
        combined[mat->sourceHash] = mat->texture;
      else if (mat->normalTexture)
        combined[mat->sourceHash] = mat->normalTexture;
    }

    size_t editedCount = 0;
    size_t hiddenCount = 0;
    for (const auto &[hash, tex] : combined) {
      if (!tex)
        continue;
      const bool edited = s_editor.isEdited(hash);
      const bool hidden = m_raster.isTextureHidden(hash);
      if (edited)
        ++editedCount;
      if (hidden)
        ++hiddenCount;
      items.push_back({hash, tex, edited, hidden});
    }

    std::sort(items.begin(), items.end(), [](const TextureItem &a, const TextureItem &b) { return a.hash < b.hash; });

    // --- Header Summary & Mod Target Controls ---
    ImGui::Text("Textures: %zu | Mod overrides: %zu%s", items.size(), s_editor.edits.size(),
                s_editor.anyUnsaved() ? " (unsaved)" : "");

#if REMIX_HAS_USD
    {
      const auto modStat = usd::modStatus();
      ImGui::TextDisabled("Target mod:");
      ImGui::SameLine();
      if (!modStat.active) {
        ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.4f, 1.0f), "Mods disabled for this session");
      } else if (modStat.mods.empty()) {
        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.35f, 1.0f), "None (create a mod below or in Capture -> Mods)");
        static char quickModName[96] = {};
        ImGui::SetNextItemWidth(std::max(120.f, ImGui::GetContentRegionAvail().x - 104.f));
        ImGui::InputTextWithHint("##QuickModName", "New mod name...", quickModName, sizeof quickModName);
        ImGui::SameLine();
        ImGui::BeginDisabled(modStat.loading || quickModName[0] == '\0');
        if (ImGui::SmallButton("Create mod")) {
          const std::string err = usd::createMod(quickModName);
          if (err.empty()) {
            s_editor.status = "Created mod \"" + std::string(quickModName) + "\" (mod.usda)";
            quickModName[0] = '\0';
          } else {
            s_editor.status = err;
          }
        }
        ImGui::EndDisabled();
      } else {
        const char *preview = s_editor.targetMod.empty() ? "<select mod>" : s_editor.targetMod.c_str();
        ImGui::SetNextItemWidth(std::max(140.f, ImGui::GetContentRegionAvail().x));
        if (ImGui::BeginCombo("##TargetModCombo", preview)) {
          for (const auto &mod : modStat.mods) {
            const bool selected = (mod.name == s_editor.targetMod);
            std::string label = mod.name;
            if (!mod.parts.enabled)
              label += " (disabled)";
            else if (!mod.parts.materials)
              label += " (materials off)";
            if (ImGui::Selectable(label.c_str(), selected)) {
              usd::setActiveEditMod(mod.name);
              s_editor.followMods();
              syncMaterialEditorOverrides();
            }
            if (selected)
              ImGui::SetItemDefaultFocus();
          }
          ImGui::EndCombo();
        }
        if (ImGui::IsItemHovered())
          ImGui::SetTooltip("Active RTX Remix mod (mod.usda) receiving material edits.\n"
                            "Manage, enable, or create mods in Capture -> Mods.");

        // Warn clearly if the selected target mod is currently disabled in Capture -> Mods.
        for (const auto &mod : modStat.mods) {
          if (mod.name == s_editor.targetMod) {
            if (!modStat.enabled || !mod.parts.enabled || !mod.parts.materials) {
              ImGui::TextColored(ImVec4(1.0f, 0.65f, 0.25f, 1.0f),
                                 "Target mod materials are disabled in Capture -> Mods");
              ImGui::SameLine();
              if (ImGui::SmallButton("Enable")) {
                usd::setModsEnabled(true);
                auto p = mod.parts;
                p.enabled = true;
                p.materials = true;
                usd::setModParts(mod.name, p);
              }
            }
            break;
          }
        }
      }
    }
#else
    ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.4f, 1.0f), "Built without USD support (live preview only)");
#endif

#if REMIX_HAS_USD
    ImGui::BeginDisabled(s_editor.targetMod.empty());
    if (ImGui::SmallButton("Save to mod")) {
      s_editor.saveToMod();
      syncMaterialEditorOverrides();
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      ImGui::SetTooltip("Write material overrides into the selected mod's mod.usda (RTX Remix USDA format).");
    ImGui::SameLine();
    ImGui::BeginDisabled(s_editor.targetMod.empty());
    if (ImGui::SmallButton("Reload")) {
      s_editor.reloadFromMod();
      syncMaterialEditorOverrides();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!s_editor.anyUnsaved());
    if (ImGui::SmallButton("Discard")) {
      s_editor.edits = s_editor.saved;
      s_editor.dirtySync = true;
      syncMaterialEditorOverrides();
      s_editor.status = "Discarded unsaved material edits";
    }
    ImGui::EndDisabled();
#endif

    if (!s_editor.status.empty())
      ImGui::TextColored(ImVec4(0.65f, 0.72f, 0.8f, 1.0f), "%s", s_editor.status.c_str());

    ImGui::Separator();

    // Check whether s_selectedHash is currently loaded
    const TextureItem *selectedItem = nullptr;
    if (s_selectedHash != 0) {
      auto it = std::find_if(items.begin(), items.end(),
                             [](const TextureItem &item) { return item.hash == s_selectedHash; });
      if (it != items.end())
        selectedItem = &(*it);
    }

    // --- Collapsible Texture Browser ---
    if (ui::Panel browserPanel{"Texture Browser", ImGuiTreeNodeFlags_DefaultOpen}) {
      // Search and Filter Row
      ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.55f);
      ImGui::InputTextWithHint("##TexSearch", "Filter hash (0x...)", s_searchFilter, sizeof(s_searchFilter));
      ImGui::SameLine();
      if (ImGui::Button("Clear") && s_searchFilter[0] != '\0') {
        s_searchFilter[0] = '\0';
      }

      ImGui::RadioButton("All", &s_filterMode, 0);
      ImGui::SameLine();
      char edtLabel[32];
      std::snprintf(edtLabel, sizeof(edtLabel), "Edited (%zu)", editedCount);
      ImGui::RadioButton(edtLabel, &s_filterMode, 1);
      ImGui::SameLine();
      char hidLabel[32];
      std::snprintf(hidLabel, sizeof(hidLabel), "Hidden (%zu)", hiddenCount);
      ImGui::RadioButton(hidLabel, &s_filterMode, 2);

      ui::SliderFloat("Size", &s_thumbSize, 48.0f, 160.0f, "%.0f px");

      // Filter Displayed Items
      std::vector<const TextureItem *> displayItems;
      displayItems.reserve(items.size());
      for (const auto &item : items) {
        if (s_filterMode == 1 && !item.edited)
          continue;
        if (s_filterMode == 2 && !item.hidden)
          continue;
        if (!matchesSearch(item.hash, s_searchFilter))
          continue;
        displayItems.push_back(&item);
      }

      // Grid of Thumbnails
      const float availWidth = ImGui::GetContentRegionAvail().x;
      const float itemSpacing = ImGui::GetStyle().ItemSpacing.x;
      const int columns = std::max(1, int((availWidth + itemSpacing) / (s_thumbSize + itemSpacing + 8.0f)));
      const float gridHeight =
          (selectedItem || s_selectedHash != 0) ? 210.0f : std::max(260.0f, ImGui::GetContentRegionAvail().y);

      ImGui::BeginChild("TextureThumbnailGrid", ImVec2(0, gridHeight), ImGuiChildFlags_Borders,
                        ImGuiWindowFlags_AlwaysVerticalScrollbar);

      auto *gridDrawList = ImGui::GetWindowDrawList();
      for (size_t i = 0; i < displayItems.size(); ++i) {
        const auto &item = *displayItems[i];
        const float aspect =
            item.texture
                ? float(std::max(1u, item.texture->pixels.width)) / float(std::max(1u, item.texture->pixels.height))
                : 1.0f;
        const ImVec2 extent(aspect >= 1.0f ? s_thumbSize : s_thumbSize * aspect,
                            aspect <= 1.0f ? s_thumbSize : s_thumbSize / aspect);

        // Only the cells in view take a thumbnail: each one holds a descriptor of the UI's pool,
        // and a map has more textures than the pool has descriptors.
        const ImVec2 padding = ImGui::GetStyle().FramePadding;
        const ImVec2 cell(extent.x + padding.x * 2, extent.y + padding.y * 2);
        ImTextureRef texRef;
        if (item.texture && ImGui::IsRectVisible(cell))
          texRef = thumbnailRef(uiTextureView(item.texture.get()), item.hash, *item.texture);

        ImGui::PushID(int(i));
        ImGui::BeginGroup();

        const bool isSelected = (item.hash == s_selectedHash);
        if (isSelected) {
          ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.16f, 0.58f, 0.82f, 0.95f));
          ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.25f, 0.72f, 0.95f, 1.0f));
        } else if (item.edited) {
          ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.62f, 0.44f, 0.12f, 0.85f));
          ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.78f, 0.56f, 0.18f, 1.0f));
        } else {
          ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.12f, 0.12f, 0.14f, 0.7f));
          ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.25f, 0.25f, 0.3f, 0.9f));
        }

        if (texRef._TexData != nullptr || texRef._TexID != ImTextureID_Invalid) {
          if (ImGui::ImageButton("##thumb", texRef, extent, ImVec2(0, 0), ImVec2(1, 1),
                                 ImVec4(0.15f, 0.15f, 0.18f, 1.0f))) {
            s_editor.selectHash(item.hash);
          }
        } else {
          char hashLabel[16];
          std::snprintf(hashLabel, sizeof(hashLabel), "%08" PRIX64, item.hash & 0xFFFFFFFF);
          if (ImGui::Button(hashLabel, cell)) {
            s_editor.selectHash(item.hash);
          }
        }

        // Crisp border & corner status badge on thumbnails.
        const ImVec2 rMin = ImGui::GetItemRectMin();
        const ImVec2 rMax = ImGui::GetItemRectMax();
        if (isSelected) {
          gridDrawList->AddRect(rMin, rMax, 0xFF40E8FFu, 2.f, 0, 2.5f);
          gridDrawList->AddRectFilled(rMin, ImVec2(rMin.x + 28.f, rMin.y + 15.f), 0xE60B2838u, 2.f);
          gridDrawList->AddText(ImVec2(rMin.x + 3.f, rMin.y + 1.f), 0xFF80F0FFu, "SEL");
        } else if (item.edited) {
          gridDrawList->AddRect(rMin, rMax, 0xE040B8FFu, 2.f, 0, 1.5f);
          gridDrawList->AddRectFilled(rMin, ImVec2(rMin.x + 22.f, rMin.y + 15.f), 0xE0382408u, 2.f);
          gridDrawList->AddText(ImVec2(rMin.x + 3.f, rMin.y + 1.f), 0xFF60D0FFu, "ED");
        }

        if (isSelected && s_scrollToSelected) {
          ImGui::SetScrollHereY(0.5f);
          s_scrollToSelected = false;
        }

        ImGui::PopStyleColor(2);

        // Context Menu
        if (ImGui::BeginPopupContextItem()) {
          s_editor.selectHash(item.hash);
          char hexBuffer[32];
          std::snprintf(hexBuffer, sizeof(hexBuffer), "0x%016" PRIX64, item.hash);

          if (ImGui::MenuItem("Edit Material PBR")) {
            s_editor.selectHash(item.hash);
          }

          if (s_editor.currentEdits().find(item.hash) != s_editor.currentEdits().end()) {
            auto &ov = s_editor.currentEdits()[item.hash];
            if (ImGui::MenuItem(ov.enabled ? "Disable Material Override" : "Enable Material Override")) {
              ov.enabled = !ov.enabled;
              s_editor.dirtySync = true;
            }
            if (ImGui::MenuItem("Reset Material Override")) {
              s_editor.currentEdits().erase(item.hash);
              s_editor.dirtySync = true;
            }
          }

          ImGui::Separator();

          if (ImGui::MenuItem("Copy Hash (Hex)")) {
            ImGui::SetClipboardText(hexBuffer);
          }

          char decBuffer[32];
          std::snprintf(decBuffer, sizeof(decBuffer), "%" PRIu64, item.hash);
          if (ImGui::MenuItem("Copy Hash (Decimal)")) {
            ImGui::SetClipboardText(decBuffer);
          }

          const bool isHidden = m_raster.isTextureHidden(s_selectedHash);
          if (ImGui::MenuItem(isHidden ? "Show" : "Hide")) {
            const bool hide = !isHidden;
            m_raster.setTextureHidden(s_selectedHash, hide);
            auto &list = settings.hideTextures;
            if (hide) {
              if (std::find(list.begin(), list.end(), s_selectedHash) == list.end())
                list.push_back(s_selectedHash);
            } else {
              list.erase(std::remove(list.begin(), list.end(), s_selectedHash), list.end());
            }
            m_profiles.edit(settings);
            s_editor.status = hide ? "Texture hidden" : "Texture shown";
          }

          ImGui::EndPopup();
        }

        // Tooltip on Hover
        if (ImGui::IsItemHovered()) {
          char hexBuffer[32];
          std::snprintf(hexBuffer, sizeof(hexBuffer), "0x%016" PRIX64, item.hash);
          ImGui::BeginTooltip();
          ImGui::Text("Hash: %s", hexBuffer);
          ImGui::Text("Size: %u x %u (%u mips)", item.texture->pixels.width, item.texture->pixels.height,
                      item.texture->pixels.levels());
          ImGui::Text("Color space: %s", item.texture->pixels.srgb ? "sRGB" : "Linear");
          if (item.edited)
            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.35f, 1.0f), "PBR Override: %s",
                               s_editor.targetMod.empty() ? "unsaved" : s_editor.targetMod.c_str());
          ImGui::TextDisabled("Click to edit PBR | Right-click for options");
          ImGui::EndTooltip();
        }

        ImGui::EndGroup();
        ImGui::PopID();

        if ((int(i) + 1) < int(displayItems.size()) && ((int(i) + 1) % columns) != 0) {
          ImGui::SameLine();
        }
      }

      ImGui::EndChild();
    }

    // --- Currently Editing Card & Material PBR Editor ---
    if (s_selectedHash != 0) {
      ImGui::Separator();
      ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.11f, 0.15f, 0.20f, 0.95f));
      ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.25f, 0.82f, 1.0f, 0.85f));
      ImGui::BeginChild("SelectedTexturePanel", ImVec2(0, 0),
                        ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);

      if (selectedItem) {
        const ImTextureRef selRef =
            thumbnailRef(uiTextureView(selectedItem->texture.get()), selectedItem->hash, *selectedItem->texture);

        const float panelH = 84.0f;
        const float aspect = float(std::max(1u, selectedItem->texture->pixels.width)) /
                             float(std::max(1u, selectedItem->texture->pixels.height));
        const ImVec2 previewExtent(aspect >= 1.0f ? panelH : panelH * aspect,
                                   aspect <= 1.0f ? panelH : panelH / aspect);

        if (selRef._TexData != nullptr || selRef._TexID != ImTextureID_Invalid) {
          ImGui::Image(selRef, previewExtent, ImVec2(0, 0), ImVec2(1, 1), ImVec4(1, 1, 1, 1),
                       ImVec4(0.25f, 0.82f, 1.0f, 0.7f));
          ImGui::SameLine();
        }
      }

      ImGui::BeginGroup();
      char hexBuffer[32];
      std::snprintf(hexBuffer, sizeof(hexBuffer), "0x%016" PRIX64, s_selectedHash);
      ImGui::TextColored(ImVec4(0.45f, 0.90f, 1.0f, 1.0f), "Editing: %s", hexBuffer);
      ImGui::SameLine();
      if (!s_editor.targetMod.empty())
        ImGui::TextColored(ImVec4(1.0f, 0.82f, 0.35f, 1.0f), "[Mod: %s]", s_editor.targetMod.c_str());
      else
        ImGui::TextDisabled("[No target mod]");

      if (selectedItem) {
        ImGui::TextDisabled("%u x %u | %u mips | %s", selectedItem->texture->pixels.width,
                            selectedItem->texture->pixels.height, selectedItem->texture->pixels.levels(),
                            selectedItem->texture->pixels.srgb ? "sRGB" : "Linear");
      } else {
        ImGui::TextDisabled("Texture hash not currently in texture table");
      }

      if (ImGui::SmallButton("Jump in grid"))
        s_scrollToSelected = true;
      ImGui::SameLine();
      if (ImGui::SmallButton("Copy"))
        ImGui::SetClipboardText(hexBuffer);
      ImGui::SameLine();
      const bool isHidden = m_raster.isTextureHidden(s_selectedHash);
      if (ImGui::SmallButton(isHidden ? "Show" : "Hide")) {
        const bool hide = !isHidden;
        m_raster.setTextureHidden(s_selectedHash, hide);
        auto &list = settings.hideTextures;
        if (hide) {
          if (std::find(list.begin(), list.end(), s_selectedHash) == list.end())
            list.push_back(s_selectedHash);
        } else {
          list.erase(std::remove(list.begin(), list.end(), s_selectedHash), list.end());
        }
        m_profiles.edit(settings);
        s_editor.status = hide ? "Texture hidden" : "Texture shown";
      }
      ImGui::SameLine();
      if (ImGui::SmallButton("Deselect"))
        s_editor.selectHash(0);
      ImGui::EndGroup();

      // Clickable picked-layers selector when a viewport click hit multiple overlapping surfaces.
      if (s_editor.lastHits.size() > 1) {
        ImGui::Separator();
        ImGui::TextDisabled("Picked layers:");
        for (size_t li = 0; li < s_editor.lastHits.size(); ++li) {
          ImGui::SameLine();
          const auto &h = s_editor.lastHits[li];
          const bool activeLayer = (li == s_editor.lastHitIndex && h.textureHash == s_selectedHash);
          char layerLabel[48];
          std::snprintf(layerLabel, sizeof(layerLabel), "%zu: %s##layer%zu", li + 1,
                        h.translucent ? "Translucent" : "Opaque", li);
          if (activeLayer) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.62f, 0.85f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.25f, 0.72f, 0.95f, 1.0f));
          }
          if (ImGui::SmallButton(layerLabel)) {
            s_editor.lastHitIndex = li;
            s_editor.pickedMarker = h;
            s_editor.hasPickedMarker = true;
            s_editor.selectHash(h.textureHash, true);
          }
          if (ImGui::IsItemHovered())
            ImGui::SetTooltip("0x%016" PRIX64 " (dist %.1f)", h.textureHash, h.distance);
          if (activeLayer)
            ImGui::PopStyleColor(2);
        }
      }

      ImGui::EndChild();
      ImGui::PopStyleColor(2);

      if (s_selectedHash != 0) {
        size_t matCount = 0;
        const auto baseMat = m_raster.findMaterialForTexture(s_selectedHash, &matCount);
        ImGui::PushID("MaterialPbrEditor");
        if (drawMaterialPbrControls(s_selectedHash, baseMat, matCount))
          syncMaterialEditorOverrides();
        ImGui::PopID();
      }
    } else {
      ImGui::TextDisabled("Select a texture above, or click any surface in the 3D viewport to pick its material.");
    }
  }
} // namespace remix
