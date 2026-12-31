// The panel's themes (ui/themes.h): complete, readable, saved and restored, and the default one
// unchanged from the panel's look before it had themes. No window.
#include "ui/profiles.h"
#include "ui/theme.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#include <imgui.h>

using namespace remix;
using namespace remix::ui;
namespace fs = std::filesystem;

static int failures = 0;
static void check(bool condition, const std::string &message) {
  if (!condition) {
    std::fprintf(stderr, "%s\n", message.c_str());
    ++failures;
  }
}

namespace {
  // ui/style.cpp's colors before themes, for a background and an accent.
  void formerColors(uint32_t background, uint32_t accentColor, ImVec4 *c) {
    using theme::rgb;
    const auto shift = [](ImVec4 v, float amount) {
      return ImVec4(std::clamp(v.x + amount, 0.f, 1.f), std::clamp(v.y + amount, 0.f, 1.f),
                    std::clamp(v.z + amount, 0.f, 1.f), v.w);
    };
    const ImVec4 region = rgb(background), accent = rgb(accentColor), panel = shift(region, 13.f / 255);
    const ImVec4 accentHover(accent.x + (1 - accent.x) * .12f, accent.y + (1 - accent.y) * .12f,
                             accent.z + (1 - accent.z) * .12f, 1);
    const auto faded = [&](float alpha) { return ImVec4(accent.x, accent.y, accent.z, alpha); };
    ImGuiStyle dark;
    ImGui::StyleColorsDark(&dark);
    std::copy(std::begin(dark.Colors), std::end(dark.Colors), c);
    c[ImGuiCol_Text] = rgb(0xe6e6e6);
    c[ImGuiCol_TextDisabled] = rgb(0x999999);
    c[ImGuiCol_WindowBg] = ImVec4(region.x, region.y, region.z, .98f);
    c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_PopupBg] = rgb(0x181818);
    c[ImGuiCol_Border] = rgb(0x262626);
    c[ImGuiCol_BorderShadow] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_FrameBg] = c[ImGuiCol_FrameBgActive] = rgb(0x1d1d1d);
    c[ImGuiCol_FrameBgHovered] = rgb(0x262626);
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive] = c[ImGuiCol_MenuBarBg] = rgb(0x1d1d1d);
    c[ImGuiCol_TitleBgCollapsed] = rgb(0x1d1d1d, .8f);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = c[ImGuiCol_Button] = rgb(0x545454);
    c[ImGuiCol_ScrollbarGrabHovered] = c[ImGuiCol_ButtonHovered] = rgb(0x656565);
    c[ImGuiCol_ScrollbarGrabActive] = rgb(0x7a7a7a);
    c[ImGuiCol_CheckMark] = rgb(0xffffff);
    c[ImGuiCol_SliderGrab] = c[ImGuiCol_ButtonActive] = accent;
    c[ImGuiCol_SliderGrabActive] = accentHover;
    c[ImGuiCol_Header] = faded(.5f);
    c[ImGuiCol_HeaderHovered] = c[ImGuiCol_ResizeGripHovered] = faded(.7f);
    c[ImGuiCol_HeaderActive] = c[ImGuiCol_SeparatorActive] = c[ImGuiCol_ResizeGripActive] = accent;
    c[ImGuiCol_Separator] = c[ImGuiCol_SeparatorHovered] = rgb(0xe6e6e6, .15f);
    c[ImGuiCol_ResizeGrip] = rgb(0xffffff, .1f);
    c[ImGuiCol_InputTextCursor] = rgb(0x71a8ff);
    c[ImGuiCol_Tab] = c[ImGuiCol_TabDimmed] = shift(region, -13.f / 255);
    c[ImGuiCol_TabHovered] = panel;
    c[ImGuiCol_TabSelected] = c[ImGuiCol_TabDimmedSelected] = region;
    c[ImGuiCol_TabSelectedOverline] = accent;
    c[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_PlotLines] = rgb(0xcccccc);
    c[ImGuiCol_PlotHistogram] = accent;
    c[ImGuiCol_TableHeaderBg] = c[ImGuiCol_TableBorderLight] = panel;
    c[ImGuiCol_TableBorderStrong] = rgb(0x1d1d1d);
    c[ImGuiCol_TableRowBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TableRowBgAlt] = rgb(0xffffff, .04f);
    c[ImGuiCol_TextLink] = rgb(0x6fa9e6);
    c[ImGuiCol_TextSelectedBg] = faded(.8f);
    c[ImGuiCol_NavCursor] = c[ImGuiCol_DragDropTarget] = accent;
    c[ImGuiCol_ModalWindowDimBg] = rgb(0x000000, .35f);
  }
  void requireFormer(uint32_t background, uint32_t accent, const char *what) {
    ImVec4 former[ImGuiCol_COUNT];
    formerColors(background, accent, former);
    for (int i = 0; i < ImGuiCol_COUNT; ++i)
      check(theme::u32(former[i]) == theme::u32(ImGui::GetStyle().Colors[i]),
            std::string(what) + " changed the color " + ImGui::GetStyleColorName(i));
  }

  // Every place text is drawn on something, by the lowest contrast it has there. `known`: pairs
  // of the default theme that were below before there were themes, and stay for the same look.
  void requireReadable(const theme::Theme &t, const theme::Palette &c, const std::string &name,
                       const std::set<std::string> &known = {}) {
    std::set<std::string> low;
    const auto pair = [&](const char *what, ImVec4 text, ImVec4 under, float least) {
      const float found = theme::contrast(theme::blend(under, text), under);
      if (found >= least)
        return;
      low.insert(what);
      if (!known.count(what)) {
        char line[200];
        std::snprintf(line, sizeof(line), "%s: %s has a contrast of %.2f, not %.1f", name.c_str(), what, found, least);
        check(false, line);
      }
    };
    using theme::blend;
    const auto text = [&](const char *what, ImVec4 under) { pair(what, c.text, under, 4.5f); };
    text("text on the background", c.region);
    text("text on a panel", c.panel);
    text("text on a subpanel", c.subpanel);
    text("text on a panel's header under the mouse", blend(c.panel, c.panelHover));
    text("text on a subpanel's header under the mouse", blend(c.subpanel, c.panelHover));
    text("text on a tab", c.tab);
    text("text on a tab under the mouse", c.tabHover);
    text("text on the selected tab", c.tabSelected);
    text("text in a popup", c.popup);
    text("text on a menu button", c.menu);
    text("text on a menu button under the mouse", c.menuHover);
    text("text in a text field", c.input);
    text("text in a text field under the mouse", c.inputHover);
    text("text in the active text field", c.inputActive);
    text("selected text", blend(c.inputActive, c.textSelection));
    text("text on a number field", c.field);
    text("text on a number field under the mouse", c.fieldHover);
    text("text on a dragged number field", c.fieldActive);
    text("text on a button", c.button);
    text("text on a button under the mouse", c.buttonHover);
    text("text on a pressed button", c.buttonActive);
    for (const auto &[where, under] : {std::pair{"a popup", c.popup}, {"a panel", c.panel}}) {
      text((std::string("text on the selected row of ") + where).c_str(), blend(under, c.row));
      text((std::string("text on the row under the mouse of ") + where).c_str(), blend(under, c.rowHover));
      text((std::string("text on the pressed row of ") + where).c_str(), blend(under, c.rowActive));
    }
    text("text on a progress bar's fill", c.histogram);
    text("text on a title bar", c.title);
    text("text on a table's header", c.tableHeader);
    text("text on every other table row", blend(c.panel, c.tableRowAlt));
    text("text on the edited texture's card", blend(c.region, c.card));
    text("text on a thumbnail", blend(c.region, c.thumb));
    text("text on a thumbnail under the mouse", blend(c.region, c.thumbHover));
    text("text on the selected thumbnail", blend(c.region, c.thumbSelected));
    text("text on the selected thumbnail under the mouse", c.thumbSelectedHover);
    text("text on an edited thumbnail", blend(c.region, c.thumbEdited));
    text("text on an edited thumbnail under the mouse", c.thumbEditedHover);
    text("text on the picked layer", c.layer);
    text("text on the picked layer under the mouse", c.layerHover);
    text("text on a delete button", c.danger);
    text("text on a delete button under the mouse", c.dangerHover);
    pair("text on a slider's fill", c.textSelected, c.accent, 4.5f);
    pair("text on a slider's fill under the mouse", c.textSelected, c.accentHover, 4.5f);
    pair("text on a slider's empty part", c.sliderText, c.field, 4.5f);
    pair("text on a slider's empty part under the mouse", c.sliderText, c.fieldHover, 4.5f);
    const float fade = t.metrics.disabledAlpha;
    for (const auto &[where, under] : {std::pair{"the background", c.region},
                                       {"a panel", c.panel},
                                       {"a subpanel", c.subpanel},
                                       {"a popup", c.popup},
                                       {"a text field", c.input},
                                       {"the edited texture's card", blend(c.region, c.card)}})
      pair((std::string("dimmed text on ") + where).c_str(), c.textDim, under, 3);
    // Disabled rows fade with what is behind their text.
    pair("disabled text on a panel", theme::withAlpha(c.text, fade), c.panel, 3);
    pair("disabled text on a subpanel", theme::withAlpha(c.text, fade), c.subpanel, 3);
    pair("a disabled button's text", theme::withAlpha(c.text, fade), blend(c.panel, theme::withAlpha(c.button, fade)),
         3);
    for (const auto &[where, under] :
         {std::pair{" on the background", c.region}, {" on a panel", c.panel}, {" in a popup", c.popup}})
      for (const auto &[what, color] : {std::pair{"an error", c.error},
                                        {"a warning", c.warning},
                                        {"a caution", c.caution},
                                        {"a notice", c.notice},
                                        {"a status line", c.status},
                                        {"a link", c.link},
                                        {"the edit target", c.editTarget},
                                        {"an edited texture", c.edited},
                                        {"a missing mod", c.noMod}})
        pair((std::string(what) + where).c_str(), color, under, 4.5f);
    pair("the edited texture's name", c.editing, blend(c.region, c.card), 4.5f);
    pair("the edited texture's mod", c.editedMod, blend(c.region, c.card), 4.5f);
    for (const auto &under : {ImVec4(0, 0, 0, 1), ImVec4(1, 1, 1, 1)}) { // over a dark and a bright picture
      pair("the selected badge", c.selectedBadgeText, blend(under, c.selectedBadge), 4.5f);
      pair("the edited badge", c.editedBadgeText, blend(under, c.editedBadge), 4.5f);
      const auto over = [&](const char *what, float alpha) {
        pair(what, c.text, blend(under, theme::withAlpha(c.region, alpha)), 4.5f);
      };
      over("text on the panel over the game", t.metrics.panelAlpha);
      over("the shader preparation notice", t.metrics.preparationAlpha);
      over("the map lighting progress", t.metrics.progressAlpha);
      over("a mod's loading line", t.metrics.cornerAlpha);
    }
    pair("a graph's labels", c.graphLabel, c.graph, 4.5f);
    pair("a graph's notes", c.graphNote, c.graph, 4.5f);
    pair("a graph's total", c.graphTotal, c.graph, 4.5f);
    pair("a graph's present time", c.graphPresent, c.graph, 3);
    for (const auto &stage : c.stages)
      pair("a graph's stage", stage, c.graph, 3);
    pair("the accent line on the background", c.line, c.region, 3);
    pair("the accent line on a panel", c.line, c.panel, 3);
    check(low == known || known.empty(), name + ": a pair listed as known to be low is not");
  }

  std::string read(const fs::path &path) {
    std::ifstream file(path);
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
  }
  void write(const fs::path &path, const std::string &text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path) << text;
  }
} // namespace

int main(int argc, char **argv) {
  if (argc != 2)
    return 2;
  const fs::path root = argv[1];
  ImGui::CreateContext();
  toolkitStyle();
  const auto &standard = theme::themes().front();
  check(theme::themes().size() >= 6 && !std::strcmp(standard.id, "openremix"), "The default theme is not first");

  // The default is the former look, also with the user's own colors.
  requireFormer(0x303030, 0x4772b3, "The default theme");
  config::PanelState panel;
  for (const auto &[background, accent] :
       {std::pair{0x101820u, 0xc04020u}, {0xf0f0f0u, 0xffe000u}, {0x303030u, 0x33aa55u}, {0x050505u, 0x4772b3u}}) {
    panel.background = background;
    panel.accent = accent;
    theme::apply(panel, {});
    requireFormer(background, accent, "Own colors on the default theme");
    check(theme::u32(theme::colors().textSelected) == 0xffffffffu, "Own colors changed the text on the accent");
  }
  panel = {};
  theme::apply(panel, {});
  requireFormer(0x303030, 0x4772b3, "Returning to the theme's colors");
  const auto &style = ImGui::GetStyle();
  check(style.FrameRounding == 4 && style.TabRounding == 4 && style.ScrollbarRounding == 12 &&
            style.FrameBorderSize == 0 && style.PopupBorderSize == 1 && style.ChildBorderSize == 0 &&
            style.WindowPadding.x == 10 && style.WindowPadding.y == 8 && style.FramePadding.x == 6 &&
            style.FramePadding.y == 3 && style.ItemSpacing.x == 8 && style.ItemSpacing.y == 2 &&
            style.ItemInnerSpacing.x == 5 && style.ItemInnerSpacing.y == 4 && style.CellPadding.x == 4 &&
            style.CellPadding.y == 2 && style.IndentSpacing == 16 && style.ScrollbarSize == 11 &&
            style.DisabledAlpha == .5f && standard.metrics.panelAlpha == .98f &&
            standard.metrics.preparationAlpha == .94f && standard.metrics.progressAlpha == .9f &&
            standard.metrics.cornerAlpha == .6f,
        "The default theme's sizes changed");

  // Complete, distinct and readable.
  static_assert(sizeof(theme::Palette) % sizeof(ImVec4) == 0);
  static_assert(ImGuiCol_COUNT == 61, "A color new in ImGui: give it a member of theme::Palette in toolkitColors()");
  std::set<std::string> ids, names;
  for (const auto &t : theme::themes()) {
    check(ids.insert(t.id).second && names.insert(t.name).second, std::string(t.id) + ": name used twice");
    check(theme::find(t.id) == &t, std::string(t.id) + ": not found by its id");
    const auto *color = reinterpret_cast<const ImVec4 *>(&t.colors);
    for (size_t i = 0; i < sizeof(theme::Palette) / sizeof(ImVec4); ++i)
      for (const float channel : {color[i].x, color[i].y, color[i].z, color[i].w})
        check(channel >= 0 && channel <= 1, std::string(t.id) + ": color " + std::to_string(i) + " is not set");
    static const std::set<std::string> former = {"text on a pressed button",
                                                 "text on a progress bar's fill",
                                                 "text on the pressed row of a popup",
                                                 "text on the pressed row of a panel",
                                                 "text on the selected thumbnail",
                                                 "text on the selected thumbnail under the mouse",
                                                 "text on an edited thumbnail",
                                                 "text on an edited thumbnail under the mouse",
                                                 "text on the picked layer",
                                                 "text on the picked layer under the mouse",
                                                 "text on a delete button under the mouse",
                                                 "text on a slider's fill under the mouse",
                                                 "a link on a panel",
                                                 "a mod's loading line",
                                                 "the accent line on the background",
                                                 "the accent line on a panel"};
    requireReadable(t, t.colors, t.id, &t == &standard ? former : std::set<std::string>{});
  }
  check(theme::find("Remixplus") && theme::find("LIGHT") && !theme::find("lights") && !theme::find("ligh") &&
            !theme::find(""),
        "Theme names are found in any case, and only whole");

  // Own colors on the other themes keep the text readable, whichever way they go.
  for (const auto &t : theme::themes().subspan(1))
    for (const uint32_t background : {0x000000u, 0x14202eu, 0x3a3a3au, 0xd8d0c4u, 0xffffffu})
      for (const uint32_t accent : {0x103060u, 0xc03030u, 0xffe000u, 0xffffffu}) {
        const auto c = theme::personalize(t, &background, &accent);
        char what[80];
        std::snprintf(what, sizeof(what), "%s with #%06x and #%06x", t.id, background, accent);
        for (const auto &[text, under] : {std::pair{c.text, c.region},
                                          {c.text, c.panel},
                                          {c.text, c.subpanel},
                                          {c.text, c.field},
                                          {c.text, c.popup},
                                          {c.text, c.buttonActive},
                                          {c.text, c.row},
                                          {c.text, c.rowHover},
                                          {c.textSelected, c.accent},
                                          {c.textSelected, c.accentHover},
                                          {c.sliderText, c.field}})
          check(theme::contrast(text, under) >= 4.4f, std::string(what) + ": text cannot be read");
        check(theme::u32(c.region) == theme::u32(theme::rgb(background)) &&
                  theme::u32(c.accent) == theme::u32(theme::rgb(accent)),
              std::string(what) + ": not the chosen colors");
      }

  // Sizes follow a theme at the display's scale, there and back.
  {
    ImGui::GetStyle() = ImGuiStyle{};
    toolkitStyle();
    ImGui::GetStyle().ScaleAllSizes(2);
    ImGui::GetStyle().FontScaleDpi = 2;
    const ImGuiStyle before = ImGui::GetStyle();
    panel.theme = "remixplus";
    theme::apply(panel, {});
    check(ImGui::GetStyle().FramePadding.y == 8 && ImGui::GetStyle().FontScaleDpi == 2 &&
              ImGui::GetStyle().FontSizeBase == before.FontSizeBase,
          "A theme's sizes are not at the display's scale");
    panel.theme.clear();
    theme::apply(panel, {});
    const auto &after = ImGui::GetStyle();
    bool same = after._MainScale == before._MainScale && after.FontScaleDpi == before.FontScaleDpi;
    for (const auto member :
         {&ImGuiStyle::FrameRounding, &ImGuiStyle::PopupRounding, &ImGuiStyle::TabRounding,
          &ImGuiStyle::ScrollbarRounding, &ImGuiStyle::FrameBorderSize, &ImGuiStyle::PopupBorderSize,
          &ImGuiStyle::ChildBorderSize, &ImGuiStyle::TabBarOverlineSize, &ImGuiStyle::IndentSpacing,
          &ImGuiStyle::ScrollbarSize, &ImGuiStyle::GrabMinSize, &ImGuiStyle::DisabledAlpha, &ImGuiStyle::SeparatorSize,
          &ImGuiStyle::TabBarBorderSize})
      same &= after.*member == before.*member;
    for (const auto member : {&ImGuiStyle::WindowPadding, &ImGuiStyle::FramePadding, &ImGuiStyle::ItemSpacing,
                              &ImGuiStyle::ItemInnerSpacing, &ImGuiStyle::CellPadding})
      same &= (after.*member).x == (before.*member).x && (after.*member).y == (before.*member).y;
    check(same, "The default's sizes did not come back");
  }

  // Which theme: the user's, else the settings', else the default; unknown names once in the log.
  panel = {};
  check(theme::apply(panel, "light").empty() && !std::strcmp(theme::current().id, "light"), "The settings' theme");
  panel.theme = "ember";
  check(theme::apply(panel, "light").empty() && !std::strcmp(theme::current().id, "ember"), "The user's theme");
  panel.theme.clear();
  const auto line = theme::apply(panel, "no-such-theme");
  check(line.find("no-such-theme") != line.npos && &theme::current() == &standard, "An unknown theme's fallback");
  check(theme::apply(panel, "no-such-theme").empty(), "An unknown theme was logged twice");

  // The state file.
  const auto start = [&](const char *name, const std::string &state) {
    write(root / name / "state.conf", state);
    config::Profiles p;
    p.startup(root / name);
    return p;
  };
  const std::string old = "panel.side = right\npanel.width = 600\npanel.tab = 2\npanel.tabs = 2\n";
  {
    const auto p = start("untouched", old + "panel.background = #303030\npanel.accent = #4772b3\n");
    check(p.panel() == config::PanelState{true, 600, 2}, "An old state's default colors are not the theme's");
    theme::apply(p.panel(), {});
    requireFormer(0x303030, 0x4772b3, "An old state");
  }
  {
    const auto p = start("colored", old + "panel.background = #202830\npanel.accent = #4772b3\n");
    theme::apply(p.panel(), "light"); // not even a game's theme changes colors the user had picked
    requireFormer(0x202830, 0x4772b3, "An old state with own colors");
  }
  {
    auto p = start("round", "");
    auto chosen = p.panel();
    chosen.theme = "graphite";
    chosen.accent = 0x303030;
    p.savePanel(chosen);
    config::Profiles again;
    again.startup(root / "round");
    check(again.panel() == chosen, "A theme with an own accent was not restored");
    chosen.accent = config::themeColor;
    chosen.theme.clear();
    again.savePanel(chosen);
    config::Profiles automatic;
    automatic.startup(root / "round");
    check(automatic.panel() == chosen, "The automatic theme was not restored");
    check(read(root / "round/state.conf").find("panel.theme = auto") != std::string::npos, "The state's theme line");
  }
  {
    const auto p = start("later", "panel.theme = from-a-later-version\n");
    check(!theme::apply(p.panel(), {}).empty() && &theme::current() == &standard, "A later version's theme");
  }
  // The setting: any name loads and comes back, so that a profile never fails over it.
  {
    config::Settings settings, loaded;
    check(config::set(settings, "rtx.native.ui.theme", "Light") == config::SetResult::Success &&
              settings.uiTheme == "Light",
          "Setting a theme");
    config::UnknownSettings unknown;
    std::vector<std::string> warnings;
    std::string error;
    check(config::parse(config::serialize(settings), loaded, unknown, warnings, error) && loaded == settings,
          "A profile with a theme did not round-trip: " + error);
    check(config::parse(config::serialize(config::Settings{}), loaded, unknown, warnings, error) &&
              loaded.uiTheme.empty(),
          "A profile without a theme did not round-trip: " + error);
    check(config::set(settings, "rtx.native.ui.theme", "a\nb") == config::SetResult::Invalid, "A theme of two lines");
  }
  ImGui::DestroyContext();
  if (!failures)
    std::printf("%zu themes checked\n", theme::themes().size());
  return failures ? 1 : 0;
}
