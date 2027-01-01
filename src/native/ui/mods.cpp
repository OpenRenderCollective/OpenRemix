#include "ui/profiles.h"
#include "ui/widgets.h"
#include <cstdio>
#include <imgui.h>

#if REMIX_HAS_USD
#include "usd/capture.h"
#include "usd/mods.h"
#endif

namespace remix::ui {
#if REMIX_HAS_USD
  namespace {
    bool part(const char *label, bool *value, size_t count, const char *tooltip) {
      char text[96];
      std::snprintf(text, sizeof text, count == size_t(-1) ? "%s" : "%s (%zu)", label, count);
      const bool changed = ui::checkbox(text, value);
      if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", tooltip);
      return changed;
    }

    void drawCapture(ProfileUi &ui) {
      using State = usd::CaptureStatus::State;
      const auto status = usd::captureStatus();
      const bool busy =
          status.state == State::Requested || status.state == State::Recording || status.state == State::Writing;
      static char name[128] = {};
      if (static bool loaded = false; !loaded) {
        std::snprintf(name, sizeof name, "%s", status.name.c_str());
        loaded = true;
      }
      if (ImGui::InputTextWithHint("Name", "capture_<date>_<time>", name, sizeof name))
        usd::setCaptureName(name);
      if (ImGui::IsItemHovered())
        ImGui::SetTooltip("File name of the next captures (button or shortcut). Empty: the date and time.\n"
                          "A capture of the same name is kept; the new one gets the time appended.");
      ImGui::BeginDisabled(busy);
      if (ImGui::Button("Capture frame"))
        usd::requestCapture();
      ImGui::EndDisabled();
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("Write the next frame's meshes, materials, textures, lights and camera as a USD\n"
                          "capture (RTX Remix layout) for the Remix Toolkit or for authoring mods.");
      ImGui::SameLine();
      const std::string label = (ui.capturingSceneCaptureShortcut  ? std::string("Press a shortcut...")
                                 : ui.sceneCaptureShortcut.empty() ? std::string("Set shortcut")
                                                                   : ui.sceneCaptureShortcut) +
                                "###Capture shortcut";
      if (ImGui::SmallButton(label.c_str()))
        ui.captureSceneCaptureShortcut = true;
      if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Shortcut that captures a frame, with this panel open or closed.\nClick, then press a "
                          "key while holding the modifiers to use.\nEscape keeps the current shortcut.");
      ImGui::TextWrapped("%s", status.directory.c_str());
      switch (status.state) {
      case State::Requested:
      case State::Recording:
        ImGui::TextUnformatted("Recording...");
        break;
      case State::Writing:
        ImGui::TextUnformatted("Writing...");
        break;
      case State::Complete:
        ImGui::TextWrapped("Saved %s", status.path.c_str());
        break;
      case State::Failed:
        ImGui::TextColored(ImVec4(1, .55f, .4f, 1), "Capture failed");
        break;
      default:
        break;
      }
      if (!status.message.empty())
        ImGui::TextColored(ImVec4(1, .55f, .4f, 1), "%s", status.message.c_str());
    }
  } // namespace
#endif

  void drawMods([[maybe_unused]] ProfileUi &ui, [[maybe_unused]] config::Settings &settings) {
#if REMIX_HAS_USD
    if (ui::Panel panel{"Scene capture", ImGuiTreeNodeFlags_DefaultOpen}) {
      drawCapture(ui);
      // The Memory section's setting, here where its absence shows.
      ui::Checkbox("Full-size textures in captures", &settings.captureRetainTextureData);
      if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Keep BC texture blocks in system memory after upload so captures can write them\n"
                          "(Memory: Retain texture data for captures). Off, the default: captures save BC\n"
                          "textures as 64-pixel stand-ins. Costs about the textures' VRAM size in system\n"
                          "memory, and applies to textures uploaded afterwards: turn it on, then load the\n"
                          "level to capture.");
      ui::Checkbox("Scene Z-up", &settings.zUp);
      if (ImGui::IsItemHovered())
        ImGui::SetTooltip("The game's world is Z-up (Quake and Source engines, Xash3D), as RTX Remix's rtx.zUp.\n"
                          "Captures declare it and mods are rotated to it. A host that sets its own axis\n"
                          "(remixapi_ConfigureUSDModsEXT) keeps it.");
    }
    ui::Panel panel{"Mods", ImGuiTreeNodeFlags_DefaultOpen};
    if (!panel)
      return;
    const auto status = usd::modStatus();
    if (!status.active) {
      ImGui::TextWrapped("Mod loading is disabled for this session.");
      return;
    }
    bool enabled = status.enabled;
    if (ui::checkbox("Enable mods", &enabled))
      usd::setModsEnabled(enabled);
    if (ImGui::IsItemHovered())
      ImGui::SetTooltip("Apply replacements. Mods stay loaded while off, so turning them back on is instant.");
    ImGui::SameLine();
    ImGui::BeginDisabled(status.loading);
    if (ImGui::Button("Reload"))
      usd::reloadMods();
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      ImGui::SetTooltip("Parse the mods directory again");
    ImGui::TextWrapped("%s", status.directory.c_str());
    if (status.loading)
      ImGui::TextUnformatted(usd::modLoadText().c_str());
    else if (!status.mods.empty())
      ImGui::Text("Loaded in %.1f s%s: geometry %.2f GB; %zu of %zu replacement materials in full", status.loadSeconds,
                  status.fromCache ? " from its cache" : "", double(status.geometryBytes) / 1e9, status.materialsInFull,
                  status.materials);
    if (!status.diagnostic.empty())
      ImGui::TextColored(ImVec4(1, .55f, .4f, 1), "%s", status.diagnostic.c_str());

    // Create a new RTX Remix mod directory + mod.usda and select it as edit target.
    static char newModName[96] = {};
    static std::string createModError;
    ImGui::SetNextItemWidth(std::max(120.f, ImGui::GetContentRegionAvail().x - 104.f));
    ImGui::InputTextWithHint("##NewModName", "New mod name...", newModName, sizeof newModName);
    ImGui::SameLine();
    ImGui::BeginDisabled(status.loading || newModName[0] == '\0');
    if (ImGui::Button("Create mod")) {
      createModError = usd::createMod(newModName);
      if (createModError.empty())
        newModName[0] = '\0';
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      ImGui::SetTooltip("Create a new RTX Remix mod (<mods>/<name>/mod.usda) and select it as the\n"
                        "active target for Material PBR edits in the Textures tab.");
    if (!createModError.empty())
      ImGui::TextColored(ImVec4(1, .55f, .4f, 1), "%s", createModError.c_str());

    ImGui::Separator();
    if (status.mods.empty()) {
      ImGui::TextWrapped(status.loading ? "No mods loaded yet." : "No mods found (mod.usda, mod.usdc or mod.usd).");
      return;
    }
    size_t on = 0;
    for (const auto &mod : status.mods)
      on += mod.parts.enabled;
    ImGui::Text("%zu of %zu mods enabled", on, status.mods.size());
    ImGui::SameLine();
    if (ImGui::SmallButton("All"))
      for (const auto &mod : status.mods)
        usd::setModEnabled(mod.name, true);
    ImGui::SameLine();
    if (ImGui::SmallButton("None"))
      for (const auto &mod : status.mods)
        usd::setModEnabled(mod.name, false);
    ImGui::SameLine();
    if (ImGui::SmallButton("Reset parts"))
      for (const auto &mod : status.mods)
        usd::setModParts(mod.name, {.enabled = mod.parts.enabled});
    if (ImGui::IsItemHovered())
      ImGui::SetTooltip("Apply every part of each enabled mod");
    const std::string editTarget = usd::activeEditMod();
    ImGui::BeginDisabled(!status.enabled);
    for (const auto &mod : status.mods) {
      auto parts = mod.parts;
      ImGui::PushID(mod.name.c_str());
      bool changed = ui::checkbox("##enabled", &parts.enabled);
      ImGui::SameLine();
      const bool isTarget = (mod.name == editTarget);
      if (ImGui::RadioButton("##editTarget", isTarget))
        usd::setActiveEditMod(mod.name);
      if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Select \"%s\" as the active target mod for Material PBR edits\n"
                          "(saved to this mod's mod.usda from the Textures tab).",
                          mod.name.c_str());
      ImGui::SameLine();
      const bool open = ImGui::TreeNodeEx(mod.name.c_str(), ImGuiTreeNodeFlags_SpanAvailWidth);
      if (isTarget) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(0.35f, 0.88f, 1.0f, 1.0f), "[Edit target]");
      }
      if (!(parts == usd::ModParts{.enabled = parts.enabled})) {
        ImGui::SameLine();
        ImGui::TextDisabled("(partial)");
      }
      if (mod.missingTextures) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(1, .55f, .4f, 1), "%zu textures missing", mod.missingTextures);
        if (ImGui::IsItemHovered())
          ImGui::SetTooltip("Not found or not decodable: the materials using them draw without them");
      }
      if (open) {
        ImGui::BeginDisabled(!parts.enabled);
        changed |= part("Meshes", &parts.meshes, mod.meshes,
                        "Replacement geometry. Off: the game's mesh draws instead (attached lights can stay).");
        changed |= part("Attached lights", &parts.lights, mod.lights, "Lights authored under mesh replacements");
        changed |= part("Fire, smoke and steam", &parts.effects, mod.emitters,
                        "Emitters authored under replacements (openremix:flow)");
        changed |= part("Light overrides", &parts.lightOverrides, mod.lightOverrides,
                        "Replacements and removals of the game's own lights");
        changed |= part("Materials", &parts.materials, mod.materials, "Material (texture) replacements");
        changed |= part("Keep original draws", &parts.keepOriginal, size_t(-1),
                        "Draw the game's mesh beside its replacement instead of hiding it");
        float scale = mod.lightScale;
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10);
        if (ImGui::SliderFloat("Light scale", &scale, 0.001f, 1000.f, "%.3g", ImGuiSliderFlags_Logarithmic))
          usd::setModLightScale(mod.name, scale);
        if (ImGui::IsItemHovered())
          ImGui::SetTooltip("Multiplies the intensity of the lights this mod authors. Lights made for RTX Remix\n"
                            "can read brighter here. Saved in the mod's mod.usda (customLayerData\n"
                            "openremix:lightScale).");
        ImGui::SameLine();
        static std::string saveError;
        ImGui::BeginDisabled(mod.lightScale == mod.authoredLightScale);
        if (ImGui::SmallButton("Save"))
          saveError = usd::saveModLightScale(mod.name);
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
          ImGui::SetTooltip("Write this light scale into the mod's mod.usda");
        if (!saveError.empty())
          ImGui::TextColored(ImVec4(1, .55f, .4f, 1), "%s", saveError.c_str());
        ImGui::EndDisabled();

        // Remove mod (with inline confirmation so it cannot be triggered by accident).
        static std::string confirmRemoveMod;
        static std::string removeError;
        if (confirmRemoveMod == mod.name) {
          ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.75f, 0.18f, 0.18f, 1.0f));
          ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.90f, 0.25f, 0.25f, 1.0f));
          if (ImGui::SmallButton("Confirm delete")) {
            removeError = usd::removeMod(mod.name);
            confirmRemoveMod.clear();
          }
          ImGui::PopStyleColor(2);
          ImGui::SameLine();
          if (ImGui::SmallButton("Cancel"))
            confirmRemoveMod.clear();
        } else {
          if (ImGui::SmallButton("Remove mod")) {
            confirmRemoveMod = mod.name;
            removeError.clear();
          }
          if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Permanently delete \"%s\" from the mods folder.", mod.name.c_str());
        }
        if (!removeError.empty() && confirmRemoveMod.empty())
          ImGui::TextColored(ImVec4(1, .55f, .4f, 1), "%s", removeError.c_str());

        ImGui::TreePop();
      }
      if (changed)
        usd::setModParts(mod.name, parts);
      ImGui::PopID();
    }
    ImGui::EndDisabled();
    ImGui::TextDisabled("Where mods replace the same asset, the first one in this list that applies it wins.");
#else
    ImGui::TextWrapped("This runtime was built without USD support.");
#endif
  }
} // namespace remix::ui
