#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace remix::config {
  struct PanelState;
}

// Which lines the performance overlay (ui/hud.h) shows, and whether it is on.
namespace remix::ui {
  // The lines, in the order they are shown.
  enum class HudItem : uint8_t {
    Device,
    Resolution,
    Fps,
    FrameTimes,
    Gpu,
    Cpu,
    Limit,
    Memory,
    Scene,
    Textures,
    Compiler,
    Passes,
    Count
  };
  struct HudItemInfo {
    const char *id;   // as rtx.native.hud names it
    const char *name; // as the panel shows it
    const char *about;
    bool standard; // shown where nothing else is chosen
  };
  std::span<const HudItemInfo> hudItems();

  // A set of lines, one bit for each HudItem.
  using HudItems = uint32_t;
  constexpr HudItems hudBit(HudItem item) { return HudItems(1) << unsigned(item); }
  inline constexpr HudItems hudAll = (HudItems(1) << unsigned(HudItem::Count)) - 1;
  HudItems hudStandard();
  // "fps,gpu", "full", "none", or "1" for the standard ones; `unknown` receives the names there are none of.
  HudItems hudItemsFrom(std::string_view text, std::string *unknown = nullptr);
  std::string hudText(HudItems items);

  struct HudChoice {
    bool shown = false;
    HudItems items = 0;
  };
  // The player's choice in the panel, else the setting's (rtx.native.hud).
  HudChoice hudChoice(const config::PanelState &panel, std::string_view setting);
} // namespace remix::ui
