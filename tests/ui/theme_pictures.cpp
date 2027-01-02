// Pictures of the panel in every theme, drawn into memory (software_draw.h): the real panel, its
// widgets, the profiles tab and the notices over a game's picture. A person judges them; the test
// only checks that they were drawn. theme_pictures FOLDER [THEME...]
#include "ui/profiles.h"
#include "ui/theme.h"
#include "ui/widgets.h"
#include "software_draw.h"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <string>
#include <vector>
#include <imgui_internal.h>
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO
#include "image/stb_image_write.h"
#include <fstream>

using namespace remix;
namespace fs = std::filesystem;

namespace {
  bool save(const software::Picture &picture, const fs::path &path) {
    std::ofstream file(path, std::ios::binary);
    stbi_write_png_to_func(
        [](void *out, void *data, int size) {
          static_cast<std::ofstream *>(out)->write(static_cast<const char *>(data), size);
        },
        &file, picture.width, picture.height, 3, picture.rgb.data(), picture.width * 3);
    return bool(file);
  }

  // Rows as the settings tabs have them, one of each widget, and every message color.
  void drawSample(void *, int tab, config::Settings &settings) {
    if (tab != int(ui::Tab::Display))
      return;
    static bool open = true;
    auto &trace = settings.trace;
    const auto &colors = ui::theme::colors();
    if (ui::Panel panel{"Upscaling", ImGuiTreeNodeFlags_DefaultOpen}) {
      int upscaler = 3;
      ui::Combo("Requested upscaler", &upscaler, "Off\0Auto\0FSR\0DLSS\0XeSS\0");
      ui::SliderFloat("FSR sharpening", &trace.fsrSharpness, 0.f, 1.f, "%.2f");
      float half = .5f, scale = 67;
      ui::SliderFloat("Exposure", &half, 0.f, 1.f, "%.2f");
      ui::DragFloat("Resolution (percent)", &scale, 1, 25, 100, "%.0f");
      ui::Checkbox("Low latency", &open);
      bool off = false;
      ui::Checkbox("Frame generation", &off);
      if (ui::Panel sub{"Sun", ImGuiTreeNodeFlags_DefaultOpen}) {
        float direction[3] = {.31f, -.82f, .47f}, color[3] = {1, .82f, .55f};
        ui::DragFloat3("Direction", direction, .01f, -1, 1, "%.2f");
        ui::ColorEdit3("Color", color);
        ImGui::BeginDisabled();
        ui::SliderFloat("Disabled slider", &half, 0.f, 1.f, "%.2f");
        ui::Checkbox("Disabled box", &open);
        ImGui::EndDisabled();
      }
    }
    if (ui::Panel panel{"Messages", ImGuiTreeNodeFlags_DefaultOpen}) {
      ImGui::TextWrapped("Plain text explains a setting in a sentence that wraps at the panel's width.");
      ImGui::TextDisabled("Dimmed text: no saved profiles");
      ImGui::TextColored(colors.error, "Error: capture failed");
      ImGui::TextColored(colors.warning, "Warning: the output is clipped");
      ImGui::SameLine();
      ImGui::TextColored(colors.caution, "Caution");
      ImGui::TextColored(colors.notice, "Notice");
      ImGui::SameLine();
      ImGui::TextColored(colors.editTarget, "[Edit target]");
      ImGui::SameLine();
      ImGui::TextColored(colors.edited, "Override authored");
      ImGui::Button("Button");
      ImGui::SameLine();
      ImGui::PushStyleColor(ImGuiCol_Button, colors.buttonActive);
      ImGui::Button("Pressed");
      ImGui::PopStyleColor();
      ImGui::SameLine();
      ImGui::PushStyleColor(ImGuiCol_Button, colors.danger);
      ImGui::Button("Confirm delete");
      ImGui::PopStyleColor();
      ImGui::SameLine();
      ImGui::Checkbox("Pause", &open);
      ImGui::Selectable("A selected row", true);
      ImGui::Selectable("A row");
      ImGui::ProgressBar(.62f, ImVec2(-1, 0), "62 / 100");
    }
    // The texture tab's thumbnails and the edited texture's card.
    if (ui::Panel panel{"Textures", ImGuiTreeNodeFlags_DefaultOpen}) {
      using ui::theme::u32;
      const auto thumb = [&](const char *name, ImVec4 color, ImVec4 mark, ImVec4 badge, ImVec4 text,
                             const char *label) {
        ImGui::PushStyleColor(ImGuiCol_Button, color);
        ImGui::Button(name, ImVec2(110, 60));
        ImGui::PopStyleColor();
        const ImVec2 min = ImGui::GetItemRectMin(), max = ImGui::GetItemRectMax();
        if (label) {
          auto *draw = ImGui::GetWindowDrawList();
          draw->AddRect(min, max, u32(mark), 2, 0, 2.5f);
          draw->AddRectFilled(min, ImVec2(min.x + 42, min.y + 22), u32(badge), 2);
          draw->AddText(ImVec2(min.x + 4, min.y + 1), u32(text), label);
        }
        ImGui::SameLine();
      };
      thumb("8F31A2C0", colors.thumbSelected, colors.selectedMark, colors.selectedBadge, colors.selectedBadgeText,
            "SEL");
      thumb("11D07B42", colors.thumbEdited, colors.editedMark, colors.editedBadge, colors.editedBadgeText, "ED");
      thumb("C4419E07", colors.thumb, {}, {}, {}, nullptr);
      ImGui::PushStyleColor(ImGuiCol_ChildBg, colors.card);
      ImGui::PushStyleColor(ImGuiCol_Border, colors.cardBorder);
      ImGui::BeginChild("Card", ImVec2(0, 60), ImGuiChildFlags_Borders);
      ImGui::TextColored(colors.editing, "Editing: 0x8F31A2C0");
      ImGui::SameLine();
      ImGui::TextColored(colors.editedMod, "[Mod: Night]");
      ImGui::EndChild();
      ImGui::PopStyleColor(2);
    }
    if (ui::Panel panel{"Graph and table", ImGuiTreeNodeFlags_DefaultOpen}) {
      const ImVec2 at = ImGui::GetCursorScreenPos(), size(ImGui::GetContentRegionAvail().x, 190);
      auto *draw = ImGui::GetWindowDrawList();
      using ui::theme::u32;
      const ImVec2 end(at.x + size.x, at.y + size.y);
      draw->AddRectFilled(at, end, u32(colors.graph), 3);
      draw->AddRect(at, end, u32(colors.graphFrame), 3);
      for (int i = 1; i < 4; ++i)
        draw->AddLine(ImVec2(at.x, at.y + size.y * float(i) / 4), ImVec2(end.x, at.y + size.y * float(i) / 4),
                      u32(colors.graphGrid));
      for (size_t line = 0; line < std::size(colors.stages); ++line) {
        std::vector<ImVec2> points;
        for (int i = 0; i <= 60; ++i)
          points.push_back(ImVec2(at.x + size.x * float(i) / 60,
                                  end.y - 14 - float(line) * 16 - 7 * std::sin(float(i) * .3f + float(line))));
        draw->AddPolyline(points.data(), int(points.size()), u32(colors.stages[line]), 0, 2.5f);
      }
      draw->AddText(ImVec2(at.x + 6, at.y + 3), u32(colors.graphLabel), "16.7 ms");
      ImGui::Dummy(size);
      if (ImGui::BeginTable("Table", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV)) {
        for (const char *name : {"Pass", "Average", "Max"})
          ImGui::TableSetupColumn(name);
        ImGui::TableHeadersRow();
        for (const char *cell :
             {"Primary rays", "1.92", "2.31", "Denoise", "0.88", "1.04", "Upscale", "0.61", "0.70"}) {
          ImGui::TableNextColumn();
          ImGui::TextUnformatted(cell);
        }
        ImGui::EndTable();
      }
    }
  }

  void notices(ImVec2 display) {
    const float scale = ImGui::GetStyle().FontScaleDpi;
    constexpr auto flags = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDecoration |
                           ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings;
    // As ui/debug_ui.cpp draws them, once over the bright and once over the dark part.
    for (const auto &[name, x, y] :
         {std::tuple{"bright", .44f, .3f}, {"dark", .56f, .3f}, {"dark2", .44f, .8f}, {"bright2", .56f, .8f}}) {
      ImGui::SetNextWindowPos(ImVec2(display.x * x, display.y * y), ImGuiCond_Always, ImVec2(.5f, .5f));
      ImGui::SetNextWindowBgAlpha(ui::theme::metrics().cornerAlpha);
      ImGui::Begin(name, nullptr, flags);
      ImGui::TextUnformatted("Loading mod: 412 / 980");
      ImGui::End();
      ImGui::SetNextWindowPos(ImVec2(display.x * x, display.y * y + 60 * scale), ImGuiCond_Always, ImVec2(.5f, .5f));
      ImGui::SetNextWindowBgAlpha(ui::theme::metrics().preparationAlpha);
      ImGui::Begin((std::string(name) + " preparation").c_str(), nullptr, flags);
      ImGui::TextUnformatted("Compiling shaders");
      ImGui::ProgressBar(.4f, ImVec2(100 * scale, 0), "40 / 100");
      ImGui::End();
    }
  }

  // One half of the picture: the panel docked to a side, on a tab.
  void half(software::Picture &picture, const fs::path &folder, const char *theme, ui::Tab tab, bool right) {
    config::Profiles profiles;
    profiles.startup(folder);
    config::PanelState panel{right, 620, int(tab)};
    panel.theme = theme;
    profiles.savePanel(panel);
    ImGui::CreateContext();
    software::begin();
    ui::toolkitStyle();
    ui::toolkitFont();
    auto &io = ImGui::GetIO();
    const float scale = 1.5f;
    ImGui::GetStyle().ScaleAllSizes(scale);
    ImGui::GetStyle().FontScaleDpi = scale;
    ui::ProfileUi state;
    io.DisplaySize = ImVec2(float(picture.width), float(picture.height));
    io.MouseDrawCursor = false;
    const auto frame = [&] {
      software::textures();
      io.DeltaTime = 1.f / 60;
      ui::theme::apply(profiles.panel(), profiles.current().uiTheme);
      ImGui::NewFrame();
      ui::drawPanel(profiles, state, nullptr, drawSample);
      if (right)
        notices(io.DisplaySize);
      ImGui::Render();
    };
    for (int i = 0; i < 3; ++i)
      frame();
    if (right) {
      // The theme list, open: its button is the one control on this tab's lower half with a tooltip.
      bool found = false;
      for (float y = 420; y < 900 && !found; y += 8) {
        io.AddMousePosEvent(float(picture.width) - 300, y);
        for (int i = 0; i < 3; ++i)
          frame();
        for (const auto *window : GImGui->Windows)
          found |= window->Active && (window->Flags & ImGuiWindowFlags_Tooltip) != 0;
      }
      io.AddMouseButtonEvent(0, true);
      frame();
      io.AddMouseButtonEvent(0, false);
      frame();
      io.AddMousePosEvent(float(picture.width) - 300, io.MousePos.y + 128);
      for (int i = 0; i < 3; ++i)
        frame();
    }
    software::draw(picture);
    ImGui::DestroyContext();
  }
} // namespace

int main(int argc, char **argv) {
  if (argc < 2)
    return 2;
  const fs::path folder = argv[1], state = folder / "state";
  fs::create_directories(state / "profiles");
  for (const char *name : {"Default", "Night driving"})
    std::ofstream(state / "profiles" / (std::string(name) + ".conf")) << "profile.version = 1\n";
  const auto wanted = [&](const char *id) {
    for (int i = 2; i < argc; ++i)
      if (!std::strcmp(argv[i], id))
        return true;
    return argc == 2;
  };
  std::vector<software::Picture> all;
  for (const auto &theme : ui::theme::themes()) {
    if (!wanted(theme.id))
      continue;
    software::Picture picture(2560, 1440);
    software::scenery(picture);
    const auto before = picture.rgb;
    half(picture, state, theme.id, ui::Tab::Display, false);
    half(picture, state, theme.id, ui::Tab::Profiles, true);
    size_t changed = 0;
    for (size_t i = 0; i < before.size(); i += 3)
      changed += std::memcmp(&before[i], &picture.rgb[i], 3) != 0;
    if (changed < before.size() / 3 / 2 || !save(picture, folder / (std::string(theme.id) + ".png"))) {
      std::fprintf(stderr, "%s: not drawn\n", theme.id);
      return 1;
    }
    all.push_back(std::move(picture));
  }
  // Side by side: the left panel of each.
  const int part = 940;
  software::Picture sheet(part * int(all.size()), 1440);
  for (size_t i = 0; i < all.size(); ++i)
    for (int y = 0; y < sheet.height; ++y)
      std::memcpy(sheet.at(int(i) * part, y), all[i].at(0, y), size_t(part) * 3);
  if (!all.empty() && !save(sheet, folder / "side-by-side.png"))
    return 1;
  std::error_code ignored;
  fs::remove_all(state, ignored);
  return 0;
}
