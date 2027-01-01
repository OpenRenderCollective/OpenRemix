#include "ui/hud_items.h"
#include "runtime/profiles.h"
#include <algorithm>
#include <cctype>
#include <iterator>

namespace remix::ui {
  namespace {
    constexpr HudItemInfo items[] = {
        {"device", "Graphics card and driver", "Their names, as the driver gives them, and the graphics API.", false},
        {"resolution", "Resolution and upscaler",
         "The size rendered, the size shown, and what turns one into the other.", false},
        {"fps", "Frame rate and frame times",
         "The last second's frame rate and average frame time, and the times that 95 % and 99 % of\n"
         "the last frames stayed under (up to ten seconds of them).",
         true},
        {"frametimes", "Frame time graph", "The last frames, one bar each, with a line at 16.7 ms.", true},
        {"gpu", "Graphics card's time", "How long it worked on a frame, and how much of the time it had work.", true},
        {"cpu", "Processor's time",
         "How long a frame took in the game, and how long OpenRemix took to prepare and submit it.", true},
        {"limit", "What limits the frame rate", "The slowest part of the last frames.", true},
        {"memory", "Graphics card's memory", "What the game uses of it, and what the driver lets it use.", true},
        {"scene", "Meshes, objects and lights", "What is in the scene now.", false},
        {"textures", "Textures", "How many are loaded.", false},
        {"compiler", "Shaders being compiled", "How many are done, and how many were asked for.", false},
        {"passes", "Slowest parts on the graphics card",
         "The ten that took longest in the newest measured frame. Needs the GPU pass timers.", false},
    };
    static_assert(std::size(items) == size_t(HudItem::Count));

    bool same(std::string_view a, std::string_view b) {
      return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](unsigned char x, unsigned char y) {
               return std::tolower(x) == std::tolower(y);
             });
    }
    // The names DXVK's HUD has for the same things.
    std::string_view ours(std::string_view name) {
      return same(name, "devinfo") || same(name, "api") ? "device"
             : same(name, "gpuload")                    ? "gpu"
             : same(name, "drawcalls")                  ? "scene"
                                                        : name;
    }
  } // namespace

  std::span<const HudItemInfo> hudItems() { return items; }

  HudItems hudStandard() {
    HudItems out = 0;
    for (size_t i = 0; i < std::size(items); ++i)
      if (items[i].standard)
        out |= HudItems(1) << i;
    return out;
  }

  HudItems hudItemsFrom(std::string_view text, std::string *unknown) {
    HudItems out = 0;
    while (!text.empty()) {
      const size_t end = std::min(text.find_first_of(",; "), text.size());
      const auto name = ours(text.substr(0, end));
      text.remove_prefix(std::min(text.size(), end + 1));
      if (name.empty() || name == "0" || same(name, "none"))
        continue;
      if (same(name, "full"))
        out |= hudAll;
      else if (name == "1" || same(name, "default"))
        out |= hudStandard();
      else {
        const auto *item = std::find_if(std::begin(items), std::end(items), [&](auto &i) { return same(i.id, name); });
        if (item != std::end(items))
          out |= HudItems(1) << (item - items);
        else if (unknown)
          *unknown += (unknown->empty() ? "" : ", ") + std::string(name);
      }
    }
    return out;
  }

  std::string hudText(HudItems chosen) {
    if (!(chosen & hudAll))
      return "none";
    if ((chosen & hudAll) == hudAll)
      return "full";
    std::string text;
    for (size_t i = 0; i < std::size(items); ++i)
      if (chosen >> i & 1)
        text += (text.empty() ? "" : ",") + std::string(items[i].id);
    return text;
  }

  HudChoice hudChoice(const config::PanelState &panel, std::string_view setting) {
    HudChoice out;
    const HudItems asked = hudItemsFrom(setting);
    out.shown = panel.hud == config::HudShown::Automatic ? asked != 0 : panel.hud == config::HudShown::On;
    if (out.shown)
      out.items = !panel.hudItems.empty() ? hudItemsFrom(panel.hudItems) : asked ? asked : hudStandard();
    return out;
  }
} // namespace remix::ui
