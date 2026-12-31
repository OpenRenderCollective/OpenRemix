#pragma once
#include <cstdint>
#include <span>
#include <string_view>
#include <imgui.h>

// The developer panel's themes, as data (ui/themes.cpp): every color ImGui and the panel's own
// widgets draw with, and the sizes of the ImGui style. ui/style.cpp applies the chosen one. How to
// add one: docs/features/ui-themes.md.
namespace remix::ui::theme {
  constexpr ImVec4 rgb(unsigned hex, float alpha = 1) {
    return ImVec4(float((hex >> 16) & 0xff) / 255, float((hex >> 8) & 0xff) / 255, float(hex & 0xff) / 255, alpha);
  }
  constexpr ImVec4 withAlpha(ImVec4 color, float alpha) { return ImVec4(color.x, color.y, color.z, alpha); }
  // A color no theme has: tests/ui/themes.cpp finds the members a theme left out by it.
  inline constexpr ImVec4 unset = ImVec4(-1, -1, -1, -1);

  // Only ImVec4 members: the test walks them as an array.
  struct Palette {
    // Text on the panel; dimmed text; text on the accent; text on a slider's empty part.
    ImVec4 text = unset, textDim = unset, textSelected = unset, sliderText = unset;
    ImVec4 region = unset, panel = unset, subpanel = unset; // the background, a section on it, a section in that
    ImVec4 panelHover = unset;                              // laid over a section's header under the mouse
    ImVec4 tab = unset, tabHover = unset, tabSelected = unset;
    // Fills with text on them (sliders, ticked boxes, pressed buttons); thin lines and marks; the
    // end of a slider's fill (alpha 0: not drawn).
    ImVec4 accent = unset, accentHover = unset, line = unset, sliderEdge = unset;
    ImVec4 field = unset, fieldHover = unset, fieldActive = unset; // number fields, sliders, boxes
    ImVec4 menu = unset, menuHover = unset, popup = unset;         // combo buttons; popups and tooltips
    ImVec4 input = unset, inputHover = unset, inputActive = unset; // text fields
    ImVec4 button = unset, buttonHover = unset, buttonActive = unset;
    ImVec4 row = unset, rowHover = unset, rowActive = unset; // list rows, menu items, tree nodes
    ImVec4 outline = unset, separator = unset, title = unset, titleCollapsed = unset;
    ImVec4 scrollTrack = unset, scroll = unset, scrollHover = unset, scrollActive = unset;
    ImVec4 mark = unset, checkedBox = unset; // ImGui's own check boxes
    ImVec4 grip = unset, gripHover = unset, cursor = unset, link = unset, textSelection = unset;
    ImVec4 plotLines = unset, plotLinesHover = unset, histogram = unset, histogramHover = unset;
    ImVec4 tableHeader = unset, tableBorder = unset, tableBorderLight = unset, tableRowAlt = unset;
    ImVec4 treeLines = unset, dropTarget = unset, unsaved = unset;
    ImVec4 windowingHighlight = unset, windowingDim = unset, modalDim = unset;
    // Messages: failures, warnings, things to look at, neutral news.
    ImVec4 error = unset, warning = unset, caution = unset, notice = unset, status = unset;
    ImVec4 danger = unset, dangerHover = unset; // a button that deletes
    // The mods list and the texture tab: names in color, the card of the edited texture, the
    // thumbnails' buttons by state, and their badges.
    ImVec4 editTarget = unset, editing = unset, editedMod = unset, edited = unset, noMod = unset;
    ImVec4 card = unset, cardBorder = unset;
    ImVec4 thumb = unset, thumbHover = unset, thumbImage = unset;
    ImVec4 thumbSelected = unset, thumbSelectedHover = unset, thumbEdited = unset, thumbEditedHover = unset;
    ImVec4 layer = unset, layerHover = unset; // the picked layer's button
    ImVec4 selectedMark = unset, selectedBadge = unset, selectedBadgeText = unset;
    ImVec4 editedMark = unset, editedBadge = unset, editedBadgeText = unset;
    // Diagnostics' graphs.
    ImVec4 graph = unset, graphFrame = unset, graphGrid = unset, graphLabel = unset, graphNote = unset;
    ImVec4 graphHover = unset, graphStart = unset, graphTotal = unset, graphPresent = unset;
    ImVec4 stages[7] = {unset, unset, unset, unset, unset, unset, unset}; // latency::Stage
    // Marks over the game's picture, not over a panel: each with a dark edge of its own.
    ImVec4 pick = unset, pickSelected = unset, pickOther = unset, pickShadow = unset, pickEdge = unset;
    ImVec4 pathLine = unset, pathLit = unset, pathBlocked = unset, pathLight = unset;
  };

  // Sizes at a display scale of 1.
  struct Metrics {
    float rounding = 4, scrollbarRounding = 12, popupRounding = 4, tabRounding = 4;
    // Lines around fields, buttons and boxes (0: none), and around popups and bordered areas.
    float frameBorder = 0, popupBorder = 1, childBorder = 0, tabOverline = 2;
    ImVec2 windowPadding = ImVec2(10, 8), framePadding = ImVec2(6, 3), itemSpacing = ImVec2(8, 2),
           itemInnerSpacing = ImVec2(5, 4), cellPadding = ImVec2(4, 2);
    float indent = 16, scrollbar = 11, disabledAlpha = .5f;
    // How solid the notices over the running game are: the panel itself, shader preparation, the
    // map lighting's progress, a mod's loading line.
    float panelAlpha = .98f, preparationAlpha = .94f, progressAlpha = .9f, cornerAlpha = .6f;
  };

  struct Theme {
    const char *id, *name; // as settings name it; as the panel shows it
    const char *about;
    Palette colors;
    Metrics metrics;
    // Keep text readable on colors the user chose (off: chosen colors apply as they did before
    // there were themes).
    bool adapt = true;
  };

  // The themes in the order the panel lists them; the first is the default.
  std::span<const Theme> themes();
  // By id, in any case; nullptr: none of that name.
  const Theme *find(std::string_view id);

  // `over` laid on an opaque `under`.
  ImVec4 blend(ImVec4 under, ImVec4 over);
  // WCAG 2 contrast of two opaque colors, 1 to 21.
  float contrast(ImVec4 a, ImVec4 b);
  // A theme's colors with the user's own background and accent (nullptr: the theme's).
  Palette personalize(const Theme &theme, const uint32_t *background, const uint32_t *accent);
} // namespace remix::ui::theme
