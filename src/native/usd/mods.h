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
  // offer: the draw of a host instance the runtime keeps (SceneReplacements). A
  // replacement that stands still is then held: it goes on drawing, and
  // modInstance need not be called for it until releaseHeld or takeWoken.
  struct Offer {
    uint64_t holder = 0; // in: the instance's handle, not 0
    bool held = false;   // out
  };
  // A mesh drawn again where it drew in this frame is the same instance (a
  // game's second pass), whatever the host calls it, and replaced once.
  // distinct: not so for draws with identities, as a scene the runtime loaded
  // itself gives each of its instances.
  bool modInstance(NativeResources &, const remixapi_InstanceInfo &, uint64_t originalHash = 0,
                   const uint64_t *alternates = nullptr, uint32_t alternateCount = 0, Offer *offer = nullptr,
                   bool distinct = false);
  // Around a frame's offers, before the scene instances' replay. rebased: the
  // scene is drawn relative to an origin, where nothing is kept or held.
  void beginOffers(NativeResources &, bool rebased);
  void endOffers();
  // The host changed the instance, or shows it no longer.
  void releaseHeld(uint64_t holder);
  // Instances released by anything else since the last call: offer them again.
  void takeWoken(std::vector<uint64_t> &holders);
  size_t heldInstances();
  // Lets go of all of them: the next offers ask for each again, as if nothing
  // were ever held (tests compare the two).
  void wakeHeld();
  // Whether a mod names a mesh under any of these keys: modInstance's first
  // look, without its drawing. key: the original hash, or the mesh handle's
  // value where there is none. The answer for a key holds while
  // modMeshGeneration() does.
  bool modNamesMesh(uint64_t key, const uint64_t *alternates = nullptr, uint32_t alternateCount = 0);
  uint64_t modMeshGeneration();
  bool modLight(NativeResources &, remixapi_LightHandle, uint64_t originalHash = 0);
  // Before a frame is presented, after the host's draws: draws the
  // replacements kept as scene instances (rtx.native.scene.keepStillMods).
  void drawKeptMods(NativeResources &);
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
    bool lightOverrides = true; // game light replacements
    bool materials = true;
    bool keepOriginal = false; // draw the game's mesh beside its replacement
    bool operator==(const ModParts &) const = default;
  };
  struct ModInfo {
    std::string name; // mod directory relative to the mods directory
    size_t meshes = 0, lights = 0, lightOverrides = 0, materials = 0;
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
