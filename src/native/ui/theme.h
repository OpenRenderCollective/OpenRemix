#pragma once
#include "ui/themes.h"
#include <string>
#include <string_view>

namespace remix::config {
  struct PanelState;
}

// The panel's current colors and sizes, shared by the ImGui style (ui/style.cpp) and the widgets
// drawn by ui/widgets.cpp. The themes they come from are ui/themes.h's.
namespace remix::ui::theme {
  // The current theme, and its colors with the user's own background and accent.
  const Theme &current();
  const Palette &colors();
  inline const Metrics &metrics() { return current().metrics; }
  // The theme chosen in the panel, else by the settings (rtx.native.ui.theme), else the default;
  // `unknown` receives a name none has.
  const Theme &choose(std::string_view panel, std::string_view settings, std::string *unknown = nullptr);
  // Applies the choices to the theme and the ImGui style when they changed; between frames, for
  // sizes change too. Returns a line for the log, once per unknown theme name, or nothing.
  std::string apply(const config::PanelState &panel, std::string_view settingsTheme);

  inline ImU32 u32(const ImVec4 &color) { return ImGui::ColorConvertFloat4ToU32(color); }

  // Sizes at a display scale of 1 (multiplied by ImGuiStyle::FontScaleDpi).
  constexpr float fontSize = 14, panelGap = 4, panelPadding = 8;
  // Width of the label column of a property row, as a fraction of the row.
  constexpr float labelColumn = .42f;
} // namespace remix::ui::theme
