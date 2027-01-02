#include "ui/profiles.h"
#include "api/imgui_compat.h"
#include "ui/hud_items.h"
#include "ui/theme.h"
#include "ui/widgets.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <imgui.h>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

namespace remix::ui {
  namespace {
    // The panel's own colors: session state, like its width and side, not a rendering profile.
    void drawPanelColors(config::PanelState &panel) {
      Panel colors{"Panel colors", ImGuiTreeNodeFlags_DefaultOpen};
      if (!colors)
        return;
      auto edit = [](const char *label, uint32_t &stored) {
        float rgb[3] = {float((stored >> 16) & 0xff) / 255, float((stored >> 8) & 0xff) / 255,
                        float(stored & 0xff) / 255};
        if (!ColorEdit3(label, rgb))
          return;
        stored = 0;
        for (float channel : rgb)
          stored = stored << 8 | uint32_t(std::lround(std::clamp(channel, 0.f, 1.f) * 255));
      };
      edit("Background", panel.background);
      edit("Accent", panel.accent);
      if (ImGui::Button("Reset colors")) {
        const config::PanelState defaults;
        panel.background = defaults.background;
        panel.accent = defaults.accent;
      }
      theme::setColors(panel.background, panel.accent);
    }

    // The tabs as shelves: rows of tab buttons that wrap at the panel's width, so each one is
    // reachable without scrolling a tab bar. The rows are balanced and stretched to the width.
    // Returns the rows it needs when they are more than `maxRows` and draws nothing: the
    // caller falls back to the scrolling tab bar (a short or very narrow panel).
    int drawTabShelves(const char *const *labels, const int *order, int count, int maxRows, int &selected) {
      const auto &style = ImGui::GetStyle();
      const float scale = style.FontScaleDpi, gap = style.ItemInnerSpacing.x, rowGap = 2 * scale;
      const float available = ImGui::GetContentRegionAvail().x, height = ImGui::GetFrameHeight();
      std::vector<float> widths(count);
      float total = 0, widest = 0;
      for (int at = 0; at < count; ++at) {
        widths[at] = ImGui::CalcTextSize(labels[order[at]], nullptr, true).x + 2 * style.FramePadding.x;
        total += widths[at] + gap;
        widest = std::max(widest, widths[at]);
      }
      // The first tab of each row, for rows no wider than `limit`.
      const auto wrap = [&](float limit, std::vector<int> *starts) {
        int rows = 1;
        float used = 0;
        if (starts)
          starts->assign(1, 0);
        for (int at = 0; at < count; ++at) {
          if (used > 0 && used + widths[at] > limit) {
            ++rows;
            used = 0;
            if (starts)
              starts->push_back(at);
          }
          used += widths[at] + gap;
        }
        return rows;
      };
      const int rows = wrap(available, nullptr);
      if (rows > maxRows || widest > available)
        return rows;
      // Balanced: the narrowest limit that still takes no more rows.
      float low = std::max(widest, total / float(rows) - gap), high = available;
      for (int i = 0; i < 12; ++i) {
        const float middle = (low + high) / 2;
        (wrap(middle, nullptr) <= rows ? high : low) = middle;
      }
      std::vector<int> starts;
      wrap(high, &starts);
      starts.push_back(count);
      auto *draw = ImGui::GetWindowDrawList();
      const ImVec2 origin = ImGui::GetCursorScreenPos();
      ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap, rowGap));
      for (size_t row = 0; row + 1 < starts.size(); ++row) {
        const int first = starts[row], end = starts[row + 1];
        float used = 0;
        for (int at = first; at < end; ++at)
          used += widths[at];
        const float extra = std::max(0.f, available - used - gap * float(end - first - 1)) / float(end - first);
        float x = origin.x;
        for (int at = first; at < end; ++at) {
          const int tab = order[at];
          const char *label = labels[tab];
          // (The last tab of a row ends on the panel's edge whatever the rounding.)
          const float right = at + 1 == end ? origin.x + available : std::floor(x + widths[at] + extra);
          const ImVec2 min(std::floor(x), origin.y + float(row) * (height + rowGap)), max(right, min.y + height);
          ImGui::SetCursorScreenPos(min);
          ImGui::PushID(tab);
          if (ImGui::InvisibleButton("Tab", ImVec2(max.x - min.x, height)))
            selected = tab;
          ImGui::PopID();
          const bool current = selected == tab;
          draw->AddRectFilled(min, max,
                              ImGui::GetColorU32(current                  ? ImGuiCol_TabSelected
                                                 : ImGui::IsItemHovered() ? ImGuiCol_TabHovered
                                                                          : ImGuiCol_Tab),
                              style.TabRounding, ImDrawFlags_RoundCornersTop);
          if (current && style.TabBarOverlineSize > 0)
            draw->AddLine(ImVec2(min.x + style.TabRounding, min.y + style.TabBarOverlineSize * .5f),
                          ImVec2(max.x - style.TabRounding, min.y + style.TabBarOverlineSize * .5f),
                          ImGui::GetColorU32(ImGuiCol_TabSelectedOverline), style.TabBarOverlineSize);
          const char *textEnd = std::strstr(label, "##");
          const float textWidth = ImGui::CalcTextSize(label, textEnd).x;
          draw->AddText(ImVec2(std::floor((min.x + max.x - textWidth) / 2), min.y + style.FramePadding.y),
                        ImGui::GetColorU32(ImGuiCol_Text), label, textEnd);
          x = right + gap;
        }
      }
      ImGui::PopStyleVar();
      // The shelves' base line, as a tab bar's.
      const float base = origin.y + float(rows) * (height + rowGap) - rowGap;
      draw->AddLine(ImVec2(origin.x, base), ImVec2(origin.x + available, base),
                    ImGui::GetColorU32(ImGuiCol_TabSelected), std::max(1.f, style.TabBarBorderSize));
      ImGui::SetCursorScreenPos(ImVec2(origin.x, base + style.ItemSpacing.y));
      ImGui::Dummy(ImVec2(0, 0));
      return rows;
    }
#if !REMIX_METAL
    // The performance overlay's settings, which are the player's and not a profile's.
    void drawHudSettings(config::PanelState &panel, ProfileUi &profileUi, const std::string &setting) {
      Panel section{"Performance overlay", ImGuiTreeNodeFlags_DefaultOpen};
      if (!section)
        return;
      auto choice = hudChoice(panel, setting);
      if (Checkbox("Show it over the game", &choice.shown))
        panel.hud = choice.shown ? config::HudShown::On : config::HudShown::Off;
      // Click, then press it (ui/menu_shortcut.cpp).
      const std::string label =
          (profileUi.capturingHudShortcut ? std::string("Press a shortcut...") : "Shortcut: " + profileUi.hudShortcut) +
          "###Overlay shortcut";
      if (ImGui::SmallButton(label.c_str()))
        profileUi.captureHudShortcut = true;
      if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Shortcut that shows and hides the overlay.\nClick, then press a key while holding the "
                          "modifiers to use (Alt, Ctrl, Shift).\nEscape keeps the current shortcut.");
      SliderFloat("Text size", &panel.hudSize, .5f, 3, "%.2f");
      int corner = int(panel.hudCorner);
      if (Combo("Corner", &corner, "Top left\0Top right\0Bottom left\0Bottom right\0"))
        panel.hudCorner = uint32_t(corner);
      const HudItems before = !panel.hudItems.empty() ? hudItemsFrom(panel.hudItems)
                              : hudItemsFrom(setting) ? hudItemsFrom(setting)
                                                      : hudStandard();
      HudItems items = before;
      for (size_t i = 0; i < hudItems().size(); ++i) {
        const auto &item = hudItems()[i];
        bool shown = items >> i & 1;
        if (Checkbox(item.name, &shown))
          items ^= HudItems(1) << i;
        if (ImGui::IsItemHovered())
          ImGui::SetTooltip("%s", item.about);
      }
      if (ImGui::Button("Everything"))
        items = hudAll;
      ImGui::SameLine();
      if (ImGui::Button("Standard lines"))
        items = hudStandard();
      if (items != before)
        panel.hudItems = hudText(items);
    }
#endif
  } // namespace

  bool drawPanel(config::Profiles &profiles, ProfileUi &profileUi, void *user, DrawSettingsTab drawTab) {
    bool open = true;
    auto panel = profiles.panel();
    const auto *viewport = ImGui::GetMainViewport();
    const float scale = ImGui::GetStyle().FontScaleDpi;
    const float width = std::min(panel.width * scale, viewport->WorkSize.x);
    const ImVec2 origin(viewport->WorkPos.x + (panel.right ? viewport->WorkSize.x - width : 0), viewport->WorkPos.y);
    ImGui::SetNextWindowPos(origin);
    ImGui::SetNextWindowSize(ImVec2(width, viewport->WorkSize.y));
    ImGui::Begin("OpenRemix", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
                     ImGuiWindowFlags_NoScrollWithMouse);
    const bool minimal = viewport->WorkSize.y < 200 * scale;
    if (!minimal) {
      const bool compact = width <= 340 * scale;
      ImGui::TextUnformatted("OpenRemix");
      ImGui::SameLine();
      if (!compact) {
        // The panel's shortcut: click, then press it (ui/menu_shortcut.cpp).
        const std::string label =
            (profileUi.capturingMenuShortcut ? std::string("Press a shortcut...") : profileUi.menuShortcut) +
            "###Panel shortcut";
        if (ImGui::SmallButton(label.c_str()))
          profileUi.captureMenuShortcut = true;
        if (ImGui::IsItemHovered())
          ImGui::SetTooltip("Shortcut that opens and closes this panel.\nClick, then press a key while holding "
                            "the modifiers to use (Alt, Ctrl, Shift).\nEscape keeps the current shortcut.");
        ImGui::SameLine();
      }
      if (ImGui::SmallButton(compact ? (panel.right ? "<" : ">") : (panel.right ? "Dock left" : "Dock right")))
        panel.right = !panel.right;
      if (compact && ImGui::IsItemHovered())
        ImGui::SetTooltip("Dock to the other edge");
      ImGui::SameLine();
      if (ImGui::SmallButton(compact ? "X" : "Close"))
        open = false;
      if (compact && ImGui::IsItemHovered())
        ImGui::SetTooltip("Close developer panel (%s)", profileUi.menuShortcut.c_str());
      // Property search across the settings tabs; Ctrl+F focuses it.
      const bool clear = profileUi.search[0] != 0;
      const float clearWidth = clear ? ImGui::CalcTextSize("Clear").x + ImGui::GetStyle().FramePadding.x * 2 +
                                           ImGui::GetStyle().ItemSpacing.x
                                     : 0;
      if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
          ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_F))
        ImGui::SetKeyboardFocusHere();
      ImGui::SetNextItemWidth(std::max(1.f, ImGui::GetContentRegionAvail().x - clearWidth));
      ImGui::InputTextWithHint("##Search", "Search settings (Ctrl+F)", profileUi.search, sizeof(profileUi.search));
      if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Shows the settings of every tab whose name holds all the words typed, in any order.\n"
                          "A panel's name matches all of its settings.");
      if (clear) {
        ImGui::SameLine();
        if (ImGui::Button("Clear"))
          profileUi.search[0] = 0;
      }
    }
    const bool hasPlugin = remixapi_imgui_HasDrawCallback() != 0;
    const int tabCount = int(hasPlugin ? Tab::Plugin : Tab::Profiles) + 1;
    // The plugin's tab: named by the plugin (the game's name), and the first of the bar.
    char pluginTab[80] = "Plugin";
    if (hasPlugin) {
      char title[56];
      remixapi_imgui_GetDrawCallbackTitle(title, int(sizeof(title)));
      std::snprintf(pluginTab, sizeof(pluginTab), "%s###Plugin tab", title);
    }
    const char *tabs[] = {"Display",     "Lighting", "Materials",       "Sky & weather", "Post-Process", "Performance",
                          "Diagnostics", "Textures", "Mods & Captures", "Profiles",      pluginTab};
    const float footerHeight = ImGui::GetFrameHeightWithSpacing() * 2 + ImGui::GetStyle().ItemSpacing.y * 2;
    auto draft = profiles.current();
    if (panel.tab >= tabCount)
      panel.tab = 0;
    const int restoreTab = panel.tab;
    // A tab's scrolling contents; the panels' backdrops (ui::Panel) reach into its padding.
    const auto contents = [&](const char *id, auto draw) {
      ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                          ImVec2(2 * theme::panelPadding * scale, ImGui::GetStyle().WindowPadding.y));
      ImGui::BeginChild(id, ImVec2(0, std::max(1.f, ImGui::GetContentRegionAvail().y - footerHeight)),
                        ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_AlwaysVerticalScrollbar);
      ImGui::PopStyleVar();
      ImGui::PushItemWidth(std::max(80.f * scale, ImGui::GetContentRegionAvail().x * .46f));
      draw();
      ImGui::PopItemWidth();
      ImGui::EndChild();
    };
    const bool searching = !minimal && profileUi.search[0] != 0;
    // The bar's order (panel.tab counts in ui::Tab's, where the plugin's is last).
    int order[std::size(tabs)];
    for (int at = 0; at < tabCount; ++at)
      order[at] = !hasPlugin ? at : at == 0 ? int(Tab::Plugin) : at - 1;
    const auto settingsTab = [&](int i) {
#if !REMIX_METAL
      if (i == int(Tab::Diagnostics))
        drawHudSettings(panel, profileUi, draft.hud);
#endif
      drawTab(user, i, draft);
    };
    const auto tabContents = [&](int i) {
      contents("Tab contents", [&] {
        if (i == int(Tab::Profiles)) {
          drawProfiles(profiles, profileUi);
          drawPanelColors(panel);
        } else if (i == int(Tab::Plugin)) {
          // The runtime's settings that are the game's, then the plugin's own.
          drawTab(user, i, draft);
          remixapi_imgui_InvokeDrawCallback();
        } else
          settingsTab(i);
      });
    };
    // Shelves may take a fifth of the panel's height; past that the tab bar scrolls instead.
    const int maxShelves = minimal ? 0 : int(viewport->WorkSize.y * .2f / (ImGui::GetFrameHeight() + 2 * scale));
    if (searching) {
      // Every settings tab at once, each a panel holding its matches.
      contents("Search results", [&] {
        setSearch(profileUi.search);
        for (int i = 0; i <= int(Tab::Capture); ++i) {
          if (i == int(Tab::Textures))
            continue;
          ImGui::PushID(i);
          if (Panel tab{tabs[i]})
            settingsTab(i);
          ImGui::PopID();
        }
        if (hasPlugin) {
          ImGui::PushID(int(Tab::Plugin));
          if (Panel tab{pluginTab})
            drawTab(user, int(Tab::Plugin), draft);
          ImGui::PopID();
        }
        const bool found = searchMatches() > 0;
        setSearch(nullptr);
        if (!found)
          ImGui::TextDisabled("No settings match \"%s\".", profileUi.search);
      });
      profileUi.restoreTab = true;
    } else if (maxShelves > 0 && drawTabShelves(tabs, order, tabCount, maxShelves, panel.tab) <= maxShelves) {
      tabContents(panel.tab);
      profileUi.restoreTab = true;
    } else if (ImGui::BeginTabBar("Settings tabs", ImGuiTabBarFlags_FittingPolicyScroll)) {
      if (minimal) {
        if (ImGui::TabItemButton(panel.right ? "<" : ">", ImGuiTabItemFlags_Trailing))
          panel.right = !panel.right;
        if (ImGui::IsItemHovered())
          ImGui::SetTooltip("Dock to the other edge");
        if (ImGui::TabItemButton("X", ImGuiTabItemFlags_Trailing))
          open = false;
        if (ImGui::IsItemHovered())
          ImGui::SetTooltip("Close developer panel (%s)", profileUi.menuShortcut.c_str());
      }
      for (int at = 0; at < tabCount; ++at) {
        const int i = order[at];
        const auto flags =
            profileUi.restoreTab && i == restoreTab ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None;
        if (ImGui::BeginTabItem(tabs[i], nullptr, flags)) {
          panel.tab = i;
          tabContents(i);
          ImGui::EndTabItem();
        }
      }
      ImGui::EndTabBar();
      profileUi.restoreTab = false;
    }
    if ((searching || panel.tab <= int(Tab::Capture) || panel.tab == int(Tab::Plugin)) && draft != profiles.current())
      profiles.edit(draft);
    ImGui::BeginChild("Profile footer", ImVec2(0, std::max(1.f, ImGui::GetContentRegionAvail().y)),
                      ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ui::drawProfileFooter(profiles, profileUi);
    ImGui::EndChild();
    // An edge handle allows horizontal resizing while preserving full height.
    const auto cursor = ImGui::GetCursorScreenPos();
    ImGui::SetCursorScreenPos(ImVec2(origin.x + (panel.right ? 0 : width - 5 * scale), origin.y));
    ImGui::InvisibleButton("Panel width", ImVec2(5 * scale, viewport->WorkSize.y));
    if (ImGui::IsItemHovered() || ImGui::IsItemActive())
      ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
    if (ImGui::IsItemActivated())
      panel.width = width / scale;
    else if (ImGui::IsItemActive())
      panel.width =
          std::clamp(panel.width + ImGui::GetIO().MouseDelta.x / scale * (panel.right ? -1.f : 1.f), 240.f, 1600.f);
    const bool resizing = ImGui::IsItemActive();
    ImGui::SetCursorScreenPos(cursor);
    ui::drawProfileDialogs(profiles, profileUi);
    ImGui::End();
    // Keep width and color edits live, but persist only after the drag ends.
    if (!resizing && !ImGui::IsMouseDown(ImGuiMouseButton_Left))
      profiles.savePanel(panel);
    else
      profiles.previewPanel(panel);
    return open;
  }
} // namespace remix::ui
