#include "ui/free_camera_input.h"
#include <imgui.h>
#include <iterator>

namespace remix::ui {
  namespace {
    struct KeyPair {
      ImGuiKey key;
      uint8_t virtualKey;
    };
    constexpr KeyPair namedKeys[] = {
        {ImGuiKey_Backspace, 0x08},
        {ImGuiKey_Tab, 0x09},
        {ImGuiKey_Enter, 0x0D},
        {ImGuiKey_KeypadEnter, 0x0D},
        {ImGuiKey_Pause, 0x13},
        {ImGuiKey_CapsLock, 0x14},
        {ImGuiKey_Escape, 0x1B},
        {ImGuiKey_Space, 0x20},
        {ImGuiKey_PageUp, 0x21},
        {ImGuiKey_PageDown, 0x22},
        {ImGuiKey_End, 0x23},
        {ImGuiKey_Home, 0x24},
        {ImGuiKey_LeftArrow, 0x25},
        {ImGuiKey_UpArrow, 0x26},
        {ImGuiKey_RightArrow, 0x27},
        {ImGuiKey_DownArrow, 0x28},
        {ImGuiKey_PrintScreen, 0x2C},
        {ImGuiKey_Insert, 0x2D},
        {ImGuiKey_Delete, 0x2E},
        {ImGuiKey_Menu, 0x5D},
        {ImGuiKey_KeypadMultiply, 0x6A},
        {ImGuiKey_KeypadAdd, 0x6B},
        {ImGuiKey_KeypadSubtract, 0x6D},
        {ImGuiKey_KeypadDecimal, 0x6E},
        {ImGuiKey_KeypadDivide, 0x6F},
        {ImGuiKey_NumLock, 0x90},
        {ImGuiKey_ScrollLock, 0x91},
        {ImGuiKey_LeftShift, 0xA0},
        {ImGuiKey_RightShift, 0xA1},
        {ImGuiKey_LeftCtrl, 0xA2},
        {ImGuiKey_RightCtrl, 0xA3},
        {ImGuiKey_LeftAlt, 0xA4},
        {ImGuiKey_RightAlt, 0xA5},
        {ImGuiKey_Semicolon, 0xBA},
        {ImGuiKey_Equal, 0xBB},
        {ImGuiKey_Comma, 0xBC},
        {ImGuiKey_Minus, 0xBD},
        {ImGuiKey_Period, 0xBE},
        {ImGuiKey_Slash, 0xBF},
        {ImGuiKey_GraveAccent, 0xC0},
        {ImGuiKey_LeftBracket, 0xDB},
        {ImGuiKey_Backslash, 0xDC},
        {ImGuiKey_RightBracket, 0xDD},
        {ImGuiKey_Apostrophe, 0xDE},
    };
  } // namespace

  void readKeys(FreeCamera::Input &input) {
    const auto add = [&](ImGuiKey key, int virtualKey) {
      input.held[size_t(virtualKey)] |= ImGui::IsKeyDown(key);
      input.pressed[size_t(virtualKey)] |= ImGui::IsKeyPressed(key, false);
    };
    for (int i = 0; i < 26; ++i)
      add(ImGuiKey(ImGuiKey_A + i), 'A' + i);
    for (int i = 0; i < 10; ++i) {
      add(ImGuiKey(ImGuiKey_0 + i), '0' + i);
      add(ImGuiKey(ImGuiKey_Keypad0 + i), 0x60 + i);
    }
    for (int i = 0; i < 24; ++i)
      add(ImGuiKey(ImGuiKey_F1 + i), config::vk::F1 + i);
    for (const auto &pair : namedKeys)
      add(pair.key, pair.virtualKey);
    add(ImGuiKey_LeftShift, config::vk::Shift);
    add(ImGuiKey_RightShift, config::vk::Shift);
    add(ImGuiKey_LeftCtrl, config::vk::Control);
    add(ImGuiKey_RightCtrl, config::vk::Control);
    add(ImGuiKey_LeftAlt, config::vk::Menu);
    add(ImGuiKey_RightAlt, config::vk::Menu);

    constexpr uint8_t buttons[] = {config::vk::LButton, config::vk::RButton, config::vk::MButton, config::vk::XButton1,
                                   config::vk::XButton2};
    for (int i = 0; i < 5; ++i) {
      input.held[buttons[i]] = ImGui::IsMouseDown(i);
      input.pressed[buttons[i]] = ImGui::IsMouseClicked(i);
    }
    const auto &io = ImGui::GetIO();
    input.wheel = io.MouseWheel;
    input.wantsText = io.WantTextInput;
    input.wantsMouse = io.WantCaptureMouse;
  }

  uint8_t virtualKeyOf(remixapi_Key key) {
    if (key >= REMIXAPI_KEY_A && key <= REMIXAPI_KEY_Z)
      return uint8_t('A' + (key - REMIXAPI_KEY_A));
    if (key >= REMIXAPI_KEY_0 && key <= REMIXAPI_KEY_9)
      return uint8_t('0' + (key - REMIXAPI_KEY_0));
    if (key >= REMIXAPI_KEY_F1 && key <= REMIXAPI_KEY_F12)
      return uint8_t(config::vk::F1 + (key - REMIXAPI_KEY_F1));
    // The others, in the order of remixapi_Key.
    constexpr uint8_t before[] = {0x1B, 0x0D, 0x09, 0x08, 0x20, 0x25, 0x27, 0x26,
                                  0x28, 0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5};
    static_assert(REMIXAPI_KEY_ESCAPE + std::size(before) == REMIXAPI_KEY_F1);
    if (key >= REMIXAPI_KEY_ESCAPE && key < REMIXAPI_KEY_F1)
      return before[key - REMIXAPI_KEY_ESCAPE];
    constexpr uint8_t after[] = {0xDE, 0xBC, 0xBD, 0xBE, 0xBF, 0xBA, 0xBB, 0xDB, 0xDC,
                                 0xDD, 0xC0, 0x2D, 0x2E, 0x24, 0x23, 0x21, 0x22};
    static_assert(REMIXAPI_KEY_APOSTROPHE + std::size(after) == REMIXAPI_KEY_PAGE_DOWN + 1);
    if (key >= REMIXAPI_KEY_APOSTROPHE && key <= REMIXAPI_KEY_PAGE_DOWN)
      return after[key - REMIXAPI_KEY_APOSTROPHE];
    return 0;
  }
} // namespace remix::ui
