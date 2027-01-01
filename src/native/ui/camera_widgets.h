#pragma once
#include "ui/join.h"
#include "ui/widgets.h"
#include <string>

// Small helpers of the camera window (ui/free_camera_window.cpp, ui/camera_path_editor.cpp).
namespace remix::ui {
  // For the item before it.
  inline void tooltip(const std::string &text) {
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled) &&
        ImGui::BeginTooltip()) {
      ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30);
      ImGui::TextUnformatted(text.c_str());
      ImGui::PopTextWrapPos();
      ImGui::EndTooltip();
    }
  }

  inline bool editText(const char *label, const char *hint, std::string &text, ImGuiInputTextFlags flags = 0) {
    const auto resize = [](ImGuiInputTextCallbackData *data) {
      if (data->EventFlag == ImGuiInputTextFlags_CallbackResize) {
        auto &value = *static_cast<std::string *>(data->UserData);
        value.resize(size_t(data->BufTextLen));
        data->Buf = value.data();
      }
      return 0;
    };
    return ImGui::InputTextWithHint(label, hint, text.data(), text.capacity() + 1,
                                    flags | ImGuiInputTextFlags_CallbackResize, resize, &text);
  }
} // namespace remix::ui
