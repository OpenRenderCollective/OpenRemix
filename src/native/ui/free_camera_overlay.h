#pragma once
#include "platform/window.h"
#include "scene/resources.h"
#include "ui/free_camera.h"

// The free camera in a runtime's frame, shared by the Vulkan and Metal ones.
namespace remix::ui {
  // Once per rendered frame, before the scene is published: moves the camera
  // and makes its view the scene's.
  void stepFreeCamera(FreeCamera &camera, NativeResources &scene);
  // Reads the UI frame's input, after ImGui::NewFrame. Returns whether the
  // settings panel is open afterwards. isPaused: a wait screen covers the game.
  bool readFreeCamera(FreeCamera &camera, RemixSdlWindow &window, const config::Settings &settings, bool isMenuOpen,
                      bool isPaused);
  // Draws the guides, the path, the camera window and the note, unless a
  // screenshot is taken. Returns whether the settings panel is open afterwards.
  bool drawFreeCamera(FreeCamera &camera, config::Profiles &profiles, bool isMenuOpen, bool isScreenshot);
  // After ImGui::Render: who gets the keyboard and mouse.
  void holdFreeCameraInput(const FreeCamera &camera, RemixSdlWindow &window, const config::Settings &settings,
                           bool isMenuOpen);
} // namespace remix::ui
