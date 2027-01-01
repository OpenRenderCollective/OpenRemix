#pragma once
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// Keys and key combinations in settings, written as RTX Remix writes them:
// names of Windows' virtual keys with commas between them ("CTRL, ALT, C"),
// or a key's number ("0x7B"). CPU only; ui/free_camera_input.cpp reads them.
namespace remix::config {
  using KeyCombination = std::vector<uint8_t>; // virtual keys; empty: no key

  namespace vk {
    enum : uint8_t {
      LButton = 0x01,
      RButton = 0x02,
      MButton = 0x04,
      XButton1 = 0x05,
      XButton2 = 0x06,
      Shift = 0x10,
      Control = 0x11,
      Menu = 0x12,
      Home = 0x24,
      F1 = 0x70,
      LShift = 0xA0,
    };
  }

  // The first name of a key is the one written; the display name is for people.
  struct KeyName {
    uint8_t key;
    std::string_view name, display;
  };
  inline constexpr KeyName keyNames[] = {
      {0x01, "LBUTTON", "Left Mouse Button"},
      {0x02, "RBUTTON", "Right Mouse Button"},
      {0x04, "MBUTTON", "Middle Mouse Button"},
      {0x05, "XBUTTON1", "Mouse Button 4"},
      {0x06, "XBUTTON2", "Mouse Button 5"},
      {0x08, "BACK", "Backspace"},
      {0x09, "TAB", "Tab"},
      {0x0D, "ENTER", "Enter"},
      {0x0D, "RETURN", "Enter"},
      {0x10, "SHFT", "Shift"},
      {0x10, "SHIFT", "Shift"},
      {0x11, "CTRL", "Ctrl"},
      {0x11, "CONTROL", "Ctrl"},
      {0x12, "ALT", "Alt"},
      {0x12, "MENU", "Alt"},
      {0x13, "PAUSE", "Pause"},
      {0x14, "CAPITAL", "Caps Lock"},
      {0x1B, "ESCAPE", "Escape"},
      {0x20, "SPACE", "Space"},
      {0x21, "PRIOR", "Page Up"},
      {0x22, "NEXT", "Page Down"},
      {0x23, "END", "End"},
      {0x24, "HOME", "Home"},
      {0x25, "LEFT", "Left Arrow"},
      {0x26, "UP", "Up Arrow"},
      {0x27, "RIGHT", "Right Arrow"},
      {0x28, "DOWN", "Down Arrow"},
      {0x2C, "SNAPSHOT", "Print Screen"},
      {0x2D, "INSERT", "Insert"},
      {0x2E, "DELETE", "Delete"},
      {0x5D, "APPS", "Menu Key"},
      {0x60, "NUMPAD0", "Numpad 0"},
      {0x61, "NUMPAD1", "Numpad 1"},
      {0x62, "NUMPAD2", "Numpad 2"},
      {0x63, "NUMPAD3", "Numpad 3"},
      {0x64, "NUMPAD4", "Numpad 4"},
      {0x65, "NUMPAD5", "Numpad 5"},
      {0x66, "NUMPAD6", "Numpad 6"},
      {0x67, "NUMPAD7", "Numpad 7"},
      {0x68, "NUMPAD8", "Numpad 8"},
      {0x69, "NUMPAD9", "Numpad 9"},
      {0x6A, "MULTIPLY", "Numpad *"},
      {0x6B, "ADD", "Numpad +"},
      {0x6D, "SUBTRACT", "Numpad -"},
      {0x6E, "DECIMAL", "Numpad ."},
      {0x6F, "DIVIDE", "Numpad /"},
      {0x90, "NUMLOCK", "Num Lock"},
      {0x91, "SCROLL", "Scroll Lock"},
      {0xA0, "LSHIFT", "Left Shift"},
      {0xA1, "RSHIFT", "Right Shift"},
      {0xA2, "LCONTROL", "Left Ctrl"},
      {0xA3, "RCONTROL", "Right Ctrl"},
      {0xA4, "LMENU", "Left Alt"},
      {0xA5, "RMENU", "Right Alt"},
      {0xBA, "OEM_1", ";"},
      {0xBB, "OEM_PLUS", "="},
      {0xBC, "OEM_COMMA", ","},
      {0xBD, "OEM_MINUS", "-"},
      {0xBE, "OEM_PERIOD", "."},
      {0xBF, "OEM_2", "/"},
      {0xC0, "OEM_3", "`"},
      {0xDB, "OEM_4", "["},
      {0xDC, "OEM_5", "\\"},
      {0xDD, "OEM_6", "]"},
      {0xDE, "OEM_7", "'"},
  };

  inline bool isLetterOrDigit(uint8_t key) { return (key >= 'A' && key <= 'Z') || (key >= '0' && key <= '9'); }
  inline bool isFunctionKey(uint8_t key) { return key >= vk::F1 && key < vk::F1 + 24; }

  inline std::string keyText(uint8_t key, bool display) {
    if (isLetterOrDigit(key))
      return std::string(1, char(key));
    if (isFunctionKey(key))
      return "F" + std::to_string(key - vk::F1 + 1);
    for (const auto &entry : keyNames)
      if (entry.key == key)
        return std::string(display ? entry.display : entry.name);
    return {};
  }

  inline uint8_t keyFromText(std::string_view text) { // 0: no such key
    std::string name;
    for (const char c : text)
      if (!std::isspace(static_cast<unsigned char>(c)))
        name += char(std::toupper(static_cast<unsigned char>(c)));
    if (name.size() == 1 && isLetterOrDigit(uint8_t(name[0])))
      return uint8_t(name[0]);
    unsigned number = 0;
    const auto digits = [&](size_t first, int base) {
      const auto end = name.data() + name.size();
      const auto result = std::from_chars(name.data() + first, end, number, base);
      return name.size() > first && result.ec == std::errc{} && result.ptr == end;
    };
    if (name.starts_with("0X"))
      return digits(2, 16) && number < 256 && !keyText(uint8_t(number), false).empty() ? uint8_t(number) : 0;
    if (name.starts_with("F") && digits(1, 10) && number >= 1 && number <= 24)
      return uint8_t(vk::F1 + number - 1);
    for (const auto &entry : keyNames)
      if (entry.name == name)
        return entry.key;
    return 0;
  }

  // False: a name that is no key; keys is then left alone. Blank text: no key.
  inline bool parseKeys(std::string_view text, KeyCombination &keys) {
    KeyCombination result;
    const bool blank = text.find_first_not_of(" \t") == text.npos;
    while (!blank) {
      const auto comma = text.find(',');
      const uint8_t key = keyFromText(text.substr(0, comma));
      if (!key)
        return false;
      if (std::find(result.begin(), result.end(), key) == result.end())
        result.push_back(key);
      if (comma == text.npos)
        break;
      text.remove_prefix(comma + 1);
    }
    keys = std::move(result);
    return true;
  }

  inline std::string formatKeys(const KeyCombination &keys) {
    std::string text;
    for (const uint8_t key : keys)
      text += (text.empty() ? "" : ", ") + keyText(key, false);
    return text;
  }

  // For sentences: "Ctrl + Alt + C".
  inline std::string describeKeys(const KeyCombination &keys) {
    if (keys.empty())
      return "(no key set)";
    if (keys.size() == 1 && keys[0] == vk::MButton)
      return "the middle mouse button";
    std::string text;
    for (const uint8_t key : keys)
      text += (text.empty() ? "" : " + ") + keyText(key, true);
    return text;
  }

  // Whether pressing all keys of a combination presses the other one as well.
  inline bool includesKeys(const KeyCombination &pressed, const KeyCombination &other) {
    return !other.empty() && std::all_of(other.begin(), other.end(), [&](uint8_t key) {
      return std::find(pressed.begin(), pressed.end(), key) != pressed.end();
    });
  }
} // namespace remix::config
