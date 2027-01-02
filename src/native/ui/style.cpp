#include "ui/profiles.h"
#include "ui/theme.h"
#include <imgui.h>

namespace remix::ui {
  namespace theme {
    namespace {
      struct Applied {
        const Theme *theme = &themes().front();
        uint32_t background = config::themeColor, accent = config::themeColor;
        bool operator==(const Applied &) const = default;
      };
      struct State {
        Applied applied;
        Palette colors = applied.theme->colors;
        std::string reported; // the unknown name last logged
      };
      State &state() {
        static State instance;
        return instance;
      }
      void setSizes(ImGuiStyle &s, const Metrics &m) {
        s.WindowRounding = 0;
        s.ChildRounding = s.FrameRounding = s.GrabRounding = m.rounding;
        s.PopupRounding = m.popupRounding;
        s.TabRounding = m.tabRounding;
        s.ScrollbarRounding = m.scrollbarRounding;
        s.WindowBorderSize = 0;
        s.ChildBorderSize = m.childBorder;
        s.FrameBorderSize = m.frameBorder;
        s.PopupBorderSize = m.popupBorder;
        s.TabBorderSize = 0;
        s.TabBarOverlineSize = m.tabOverline;
        s.WindowPadding = m.windowPadding;
        s.FramePadding = m.framePadding;
        s.ItemSpacing = m.itemSpacing;
        s.ItemInnerSpacing = m.itemInnerSpacing;
        s.CellPadding = m.cellPadding;
        s.IndentSpacing = m.indent;
        s.ScrollbarSize = m.scrollbar;
        s.GrabMinSize = 10;
        s.DisabledAlpha = m.disabledAlpha;
        s.SeparatorTextBorderSize = 1;
      }
    } // namespace

    const Theme &current() { return *state().applied.theme; }
    const Palette &colors() { return state().colors; }

    const Theme &choose(std::string_view panel, std::string_view settings, std::string *unknown) {
      for (const auto name : {panel, settings})
        if (!name.empty()) {
          if (const auto *theme = find(name))
            return *theme;
          if (unknown && unknown->empty())
            *unknown = name;
        }
      return themes().front();
    }

    std::string apply(const config::PanelState &panel, std::string_view settingsTheme) {
      auto &s = state();
      std::string unknown, line;
      const Applied next{&choose(panel.theme, settingsTheme, &unknown), panel.background, panel.accent};
      if (unknown != s.reported) {
        s.reported = unknown;
        if (!unknown.empty())
          line = "OpenRemix panel theme \"" + unknown + "\" unknown, using \"" + next.theme->id + "\"";
      }
      if (next == s.applied)
        return line;
      const bool sizes = next.theme != s.applied.theme;
      s.applied = next;
      s.colors = personalize(*next.theme, next.background == config::themeColor ? nullptr : &next.background,
                             next.accent == config::themeColor ? nullptr : &next.accent);
      if (sizes) {
        // A fresh style at the display's scale, as when the panel was set up; the font stays.
        auto &style = ImGui::GetStyle();
        ImGuiStyle fresh;
        setSizes(fresh, next.theme->metrics);
        fresh.ScaleAllSizes(style.FontScaleDpi);
        fresh.FontSizeBase = style.FontSizeBase;
        fresh.FontScaleMain = style.FontScaleMain;
        fresh.FontScaleDpi = style.FontScaleDpi;
        fresh._NextFrameFontSizeBase = style._NextFrameFontSizeBase;
        style = fresh;
      }
      toolkitColors();
      return line;
    }
  } // namespace theme

  void toolkitColors() {
    const auto &p = theme::colors();
    ImGui::StyleColorsDark();
    auto &c = ImGui::GetStyle().Colors;
    c[ImGuiCol_Text] = p.text;
    c[ImGuiCol_TextDisabled] = p.textDim;
    c[ImGuiCol_WindowBg] = theme::withAlpha(p.region, theme::metrics().panelAlpha);
    c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_PopupBg] = p.popup;
    c[ImGuiCol_Border] = p.outline;
    c[ImGuiCol_BorderShadow] = ImVec4(0, 0, 0, 0);
    // Frames are the text fields that ImGui still draws (InputText, InputFloat).
    c[ImGuiCol_FrameBg] = p.input;
    c[ImGuiCol_FrameBgHovered] = p.inputHover;
    c[ImGuiCol_FrameBgActive] = p.inputActive;
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive] = c[ImGuiCol_MenuBarBg] = p.title;
    c[ImGuiCol_TitleBgCollapsed] = p.titleCollapsed;
    c[ImGuiCol_ScrollbarBg] = p.scrollTrack;
    c[ImGuiCol_ScrollbarGrab] = p.scroll;
    c[ImGuiCol_ScrollbarGrabHovered] = p.scrollHover;
    c[ImGuiCol_ScrollbarGrabActive] = p.scrollActive;
    c[ImGuiCol_CheckMark] = p.mark;
    c[ImGuiCol_CheckboxSelectedBg] = p.checkedBox;
    c[ImGuiCol_SliderGrab] = p.accent;
    c[ImGuiCol_SliderGrabActive] = p.accentHover;
    c[ImGuiCol_Button] = p.button;
    c[ImGuiCol_ButtonHovered] = p.buttonHover;
    c[ImGuiCol_ButtonActive] = p.buttonActive;
    // Headers are list rows and menu items (the panels draw their own headers).
    c[ImGuiCol_Header] = p.row;
    c[ImGuiCol_HeaderHovered] = p.rowHover;
    c[ImGuiCol_HeaderActive] = p.rowActive;
    c[ImGuiCol_Separator] = c[ImGuiCol_SeparatorHovered] = p.separator;
    c[ImGuiCol_SeparatorActive] = p.line;
    c[ImGuiCol_ResizeGrip] = p.grip;
    c[ImGuiCol_ResizeGripHovered] = p.gripHover;
    c[ImGuiCol_ResizeGripActive] = p.line;
    c[ImGuiCol_InputTextCursor] = p.cursor;
    c[ImGuiCol_Tab] = c[ImGuiCol_TabDimmed] = p.tab;
    c[ImGuiCol_TabHovered] = p.tabHover;
    c[ImGuiCol_TabSelected] = c[ImGuiCol_TabDimmedSelected] = p.tabSelected;
    c[ImGuiCol_TabSelectedOverline] = p.line;
    c[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_PlotLines] = p.plotLines;
    c[ImGuiCol_PlotLinesHovered] = p.plotLinesHover;
    c[ImGuiCol_PlotHistogram] = p.histogram;
    c[ImGuiCol_PlotHistogramHovered] = p.histogramHover;
    c[ImGuiCol_TableHeaderBg] = p.tableHeader;
    c[ImGuiCol_TableBorderStrong] = p.tableBorder;
    c[ImGuiCol_TableBorderLight] = p.tableBorderLight;
    c[ImGuiCol_TableRowBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TableRowBgAlt] = p.tableRowAlt;
    c[ImGuiCol_TextLink] = p.link;
    c[ImGuiCol_TextSelectedBg] = p.textSelection;
    c[ImGuiCol_TreeLines] = p.treeLines;
    c[ImGuiCol_DragDropTarget] = p.dropTarget;
    c[ImGuiCol_DragDropTargetBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_UnsavedMarker] = p.unsaved;
    c[ImGuiCol_NavCursor] = p.line;
    c[ImGuiCol_NavWindowingHighlight] = p.windowingHighlight;
    c[ImGuiCol_NavWindowingDimBg] = p.windowingDim;
    c[ImGuiCol_ModalWindowDimBg] = p.modalDim;
  }

  void toolkitStyle() {
    theme::setSizes(ImGui::GetStyle(), theme::metrics());
    toolkitColors();
  }
} // namespace remix::ui
