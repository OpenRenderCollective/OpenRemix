#pragma once
#include "runtime/key_binding.h"
#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace remix::config {
  // The free camera (ui/free_camera.h, docs/features/free-camera.md). The keys
  // in a profile are Remix Plus's: rtx.camera.*, rtx.freeCamera* and
  // rtx.freeCam.*, with its defaults, so that a configuration carries over.
  struct FreeCameraSettings {
    bool enabled = false;
    bool locked = false;
    // The start offset from the game's camera, read when the camera starts:
    // along the world's axes, and radians.
    std::array<float, 3> startPosition = {0, 0, 0};
    float startYaw = 0, startPitch = 0;
    float speed = 200;      // centimetres a second (trace.sceneScale gives the game's units)
    float turningSpeed = 1; // half turns a second, with the keys
    bool invertY = false;
    float mouseSensitivity = .1f; // degrees a mouse step
    enum class WorldUp : uint32_t { GameSettings, Y, Z };
    WorldUp worldUp = WorldUp::GameSettings;
    bool keepHorizonLevel = true;
    bool moveForwardLevel = false;
    float movementSmoothing = .08f, turnSmoothing = 0; // seconds
    bool followGameCamera = false;
    float blendBackSeconds = 0;
    float glideSeconds = 1.5f;
    std::string folder; // empty: CameraPaths in the profiles' folder
    bool hideViewModel = true;
    bool holdGameInput = true;
    // Also in a game whose own window Remix draws into (platform/host_input.h).
    bool holdInputInNativeHosts = false;
    float secondsBetweenKeys = 3;
    bool showPathInWorld = true;
    bool guideThirds = false, guideCenter = false, guideSafeArea = false;
    enum class FrameShape : uint32_t { Screen, Wide, Cinema, CinemaWide, Classic, Square, Upright };
    FrameShape guideFrameShape = FrameShape::Screen;
    bool useGamepad = false;

    KeyCombination keyMoveForward = {'W'}, keyMoveBack = {'S'}, keyMoveLeft = {'A'}, keyMoveRight = {'D'};
    KeyCombination keyMoveUp = {'E'}, keyMoveDown = {'Q'};
    KeyCombination keyMoveFaster = {vk::LShift}, keyMoveSlower = {'C'};
    // Remix's names are those of a flight stick: "pitch down" raises the view.
    KeyCombination keyPitchDown = {'I'}, keyPitchUp = {'K'}, keyYawLeft = {'J'}, keyYawRight = {'L'};
    KeyCombination keyRollLeft = {'U'}, keyRollRight = {'O'}, keyLevelHorizon = {'R'};
    KeyCombination keyJumpToGameCamera = {vk::Home}, keySwitchControls = {vk::MButton};
    KeyCombination keyToggleWindow = {vk::Control, vk::Menu, 'C'};
    KeyCombination keyPlayPath = {'P'}, keyAddPathKey = {'N'}, keyRecordPath = {'M'}, keyHideInterface = {'H'};
    bool operator==(const FreeCameraSettings &) const = default;
  };

  // The keys above, which hosts may set (remixapi_SetConfigVariable).
  inline bool isFreeCameraKey(std::string_view key) {
    return key.starts_with("rtx.freeCam.") || key.starts_with("rtx.freeCamera") ||
           key.starts_with("rtx.camera.freeCamera") || key == "rtx.camera.enableFreeCamera" ||
           key == "rtx.camera.lockFreeCamera" || key == "rtx.holdGameInputInNativeHosts";
  }
} // namespace remix::config
