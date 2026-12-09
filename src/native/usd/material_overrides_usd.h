#pragma once

#include "scene/material_overrides.h"

#include <cstdint>
#include <filesystem>
#include <set>
#include <string>

namespace remix::usd {
  // Creates a new RTX Remix-compatible mod.usda file at `modPath`.
  bool createEmptyModFile(const std::filesystem::path &modPath, double metersPerUnit, uint32_t upAxis,
                          std::string *error = nullptr);

  // Loads material overrides authored under /RootNode/Looks/mat_<HASH>/Shader
  // from a mod's mod.usda (or .usd/.usdc) layer.
  // `editorOnlyHashes` (optional) receives hashes whose prim only authors
  // editor overrides (no replacement texture assets), so the runtime avoids
  // double-applying them through both m_modMaterials and m_materialOverrides.
  bool loadModMaterialOverrides(const std::string &modPath, scene::MaterialOverrideMap &out,
                                std::set<uint64_t> *editorOnlyHashes = nullptr, std::string *error = nullptr);

  // Writes `overrides` into `modPath` in RTX Remix-compatible USDA format under
  // /RootNode/Looks/mat_<HASH>/Shader, preserving any existing meshes, lights,
  // sublayers, texture inputs, and unrelated materials.
  // Hashes in `removedHashes` have their editor-managed attributes stripped
  // (and empty mat_<HASH> prims removed).
  bool saveModMaterialOverrides(const std::string &modPath, const scene::MaterialOverrideMap &overrides,
                                const std::set<uint64_t> &removedHashes, std::string *error = nullptr);
} // namespace remix::usd
