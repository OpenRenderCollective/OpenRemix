#pragma once
#include "scene/material_overrides.h"
#include <cstdint>
#include <remix/remix_c.h>
#include <string>
#include <utility>
#include <vector>
namespace remix {
  class NativeResources;
}
namespace remix::usd {
  void startMods(bool disabled);
  void stopMods(NativeResources &);
  void modBoundary(NativeResources &);
  bool modInstance(NativeResources &, const remixapi_InstanceInfo &, uint64_t originalHash = 0,
                   const uint64_t *alternates = nullptr, uint32_t alternateCount = 0);
  // Whether a mod names a mesh under any of these keys: modInstance's first
  // look, without its drawing. key: the original hash, or the mesh handle's
  // value where there is none. The answer for a key holds while
  // modMeshGeneration() does.
  bool modNamesMesh(uint64_t key, const uint64_t *alternates = nullptr, uint32_t alternateCount = 0);
  uint64_t modMeshGeneration();
  bool modLight(NativeResources &, remixapi_LightHandle, uint64_t originalHash = 0);
  // How many mods load now, or will because their files changed (seen within
  // about 0.1 s for a mod's own mod.usd*). One that failed has finished. Any
  // thread, without waiting (remixapi_GetLoadingModCount).
  uint32_t modsLoading();
  remixapi_ErrorCode configureMods(const char *directory, double meters, uint32_t axis, bool watch);
  const char *modDiagnostic();
  // Host units mods are converted to (configureMods): meters per unit and up
  // axis (1 Y, 2 Z). USD captures are written in them.
  std::pair<double, uint32_t> modUnits();

  // Developer panel view of the loaded mods. Toggles keep every mod loaded:
  // they change which replacements apply from the next frame on.
  // What of a mod applies.
  struct ModParts {
    bool enabled = true;
    bool meshes = true;         // replacement geometry
    bool lights = true;         // lights authored under mesh replacements
    bool effects = true;        // fire, smoke and steam (openremix:flow)
    bool lightOverrides = true; // game light replacements
    bool materials = true;
    bool keepOriginal = false; // draw the game's mesh beside its replacement
    bool operator==(const ModParts &) const = default;
  };
  struct ModInfo {
    std::string name; // mod directory relative to the mods directory
    size_t meshes = 0, lights = 0, lightOverrides = 0, materials = 0;
    size_t emitters = 0;        // of fire, smoke and steam
    size_t missingTextures = 0; // left out of their materials (not found or not decodable)
    std::string path;           // its mod.usda (.usdc, .usd)
    // What the intensity of the lights the mod authors is multiplied by: its
    // mod.usda's customLayerData openremix:lightScale (RTX Remix's lights
    // read brighter here), or the Mods tab's (lightScale).
    float authoredLightScale = 1, lightScale = 1;
    ModParts parts;
  };
  struct ModStatus {
    bool active = false;  // mod loading started
    bool enabled = true;  // replacements applied at all
    bool loading = false; // a load is in flight
    std::string directory, diagnostic;
    std::vector<ModInfo> mods;
    // The loaded mods: seconds the load took, and their geometry in memory.
    double loadSeconds = 0;
    bool fromCache = false;    // Every mod came from its cache file (usd/mod_cache.h).
    bool cacheWriting = false; // A cache file is still being written.
    uint64_t geometryBytes = 0;
    size_t materials = 0, materialsInFull = 0;
  };
  ModStatus modStatus();
  // What a load in flight is doing, as the corner of the screen says it ("":
  // none is).
  std::string modLoadText();
  // Whether video memory is short: streamed mod textures not in use go.
  void setModMemoryPressure(bool pressure);
  // Seconds after which they go without that, once nothing draws them
  // (rtx.native.scene.modTextureIdleSeconds; 0: never).
  void setModTextureIdle(uint32_t seconds);
  // rtx.enableReplacementAssets, passed on before every modBoundary: from the
  // next frame on nothing of any mod draws, or all of it again. The mods stay
  // loaded, and follow their files, while off.
  void setModsEnabled(bool enabled);
  void setModEnabled(const std::string &name, bool enabled);
  void setModParts(const std::string &name, const ModParts &parts);
  void reloadMods();
  // The Mods tab's light scale for a mod (until saved or reloaded).
  void setModLightScale(const std::string &name, float scale);
  // Writes a mod's light scale into its mod.usda. Empty, or why it could not.
  std::string saveModLightScale(const std::string &name);

  // Active target mod for Material PBR editing (shared between Capture -> Mods and Textures tabs).
  std::string activeEditMod();
  void setActiveEditMod(const std::string &name);
  // Creates a new empty RTX Remix mod (<modsDir>/<name>/mod.usda) and selects it as edit target.
  std::string createMod(const std::string &name);
  // Permanently deletes a mod directory (or mod file) from the mods directory and reloads mods.
  std::string removeMod(const std::string &name);
  // Material overrides authored in the given mod's mod.usda.
  scene::MaterialOverrideMap modMaterialOverrides(const std::string &name);
  // Bumped whenever mods finish loading or a mod's saved material overrides change.
  uint64_t modMaterialGeneration();
  // Live unsaved draft overrides from the Textures tab for `modName`.
  void setMaterialEditorPreview(const std::string &modName, const scene::MaterialOverrideMap &draft, bool hasDraft);
  // Writes material overrides into `modName`'s mod.usda in RTX Remix USDA format.
  // Returns empty string on success, or an error message.
  std::string saveModMaterialOverrides(const std::string &modName, const scene::MaterialOverrideMap &overrides);
} // namespace remix::usd
