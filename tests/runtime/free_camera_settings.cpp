// The free camera's settings and keys (runtime/free_camera_settings.h,
// runtime/key_binding.h): Remix Plus's names and texts, read and written.
#include "runtime/settings.h"
#include <cstdio>
#include <cstdlib>

using namespace remix::config;
static void require(bool condition, const char *message) {
  if (!condition) {
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
  }
}

int main() {
  KeyCombination keys;
  require(parseKeys("CTRL, ALT, C", keys) && keys == KeyCombination{vk::Control, vk::Menu, 'C'}, "A combination");
  require(formatKeys(keys) == "CTRL, ALT, C" && describeKeys(keys) == "Ctrl + Alt + C", "Its texts");
  require(parseKeys(" lshift ", keys) && keys == KeyCombination{vk::LShift}, "Lower case and spaces");
  require(parseKeys("0x7b", keys) && keys == KeyCombination{vk::F1 + 11} && formatKeys(keys) == "F12", "A number");
  require(parseKeys("f24", keys) && !parseKeys("F25", keys) && !parseKeys("CTRL,", keys) && !parseKeys("NOKEY", keys) &&
              keys == KeyCombination{vk::F1 + 23},
          "A name that is no key changes nothing");
  require(parseKeys("  ", keys) && keys.empty(), "Blank: no key");
  for (int key = 1; key < 256; ++key)
    if (const auto name = keyText(uint8_t(key), false); !name.empty())
      require(keyFromText(name) == key, "A written key reads back");
  require(includesKeys({vk::Control, 'C'}, {'C'}) && !includesKeys({'C'}, {vk::Control, 'C'}) &&
              !includesKeys({'C'}, {}),
          "Keys within keys");

  // A Remix Plus configuration, as its rtx.conf writes it.
  const std::pair<const char *, const char *> plus[] = {
      {"rtx.camera.enableFreeCamera", "True"},
      {"rtx.camera.lockFreeCamera", "False"},
      {"rtx.camera.freeCameraPosition", "1.5, -2, 3000"},
      {"rtx.camera.freeCameraYaw", "0.5"},
      {"rtx.camera.freeCameraPitch", "-0.25"},
      {"rtx.freeCameraSpeed", "300"},
      {"rtx.freeCameraTurningSpeed", "0.5"},
      {"rtx.freeCameraInvertY", "True"},
      {"rtx.freeCam.mouseSensitivity", "0.2"},
      {"rtx.freeCam.worldUp", "2"},
      {"rtx.freeCam.keepHorizonLevel", "False"},
      {"rtx.freeCam.blendBackSeconds", "1"},
      {"rtx.freeCam.guideFrameShape", "3"},
      {"rtx.freeCam.folder", "My Paths"},
      {"rtx.freeCam.keyMoveForward", "UP"},
      {"rtx.freeCam.keyToggleWindow", "CTRL, F9"},
      {"rtx.holdGameInputInNativeHosts", "True"},
  };
  Settings settings;
  for (const auto &[key, value] : plus)
    require(isFreeCameraKey(key) && set(settings, key, value) == SetResult::Success, key);
  const auto &camera = settings.freeCamera;
  require(camera.enabled && camera.startPosition == std::array<float, 3>{1.5f, -2, 3000} && camera.speed == 300 &&
              camera.worldUp == FreeCameraSettings::WorldUp::Z &&
              camera.guideFrameShape == FreeCameraSettings::FrameShape::CinemaWide && camera.folder == "My Paths" &&
              camera.keyMoveForward == KeyCombination{0x26} &&
              camera.keyToggleWindow == KeyCombination{vk::Control, 0x78},
          "The values arrive");
  Settings copy;
  UnknownSettings unknown;
  std::vector<std::string> warnings;
  std::string error;
  settings.freeCamera.keyRollLeft.clear(); // a key taken away stays away
  require(parse(serialize(settings, {}), copy, unknown, warnings, error) && copy.freeCamera == settings.freeCamera &&
              unknown.empty(),
          "A profile keeps them");
  for (const auto &[key, value] : {std::pair{"rtx.freeCam.worldUp", "3"},
                                   {"rtx.freeCam.blendBackSeconds", "4"},
                                   {"rtx.camera.freeCameraPosition", "1, 2"},
                                   {"rtx.camera.freeCameraPosition", "1,2,3,4"},
                                   {"rtx.freeCam.keyMoveUp", "WHATEVER"}})
    require(set(settings, key, value) == SetResult::Invalid, "A bad value is refused");
  require(!isFreeCameraKey("rtx.camera.useFreeCameraForComponents"), "Remix Logic does not exist here");
  std::puts("Free camera settings passed");
}
