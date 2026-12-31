#pragma once
#include "remix/remix_c.h"
#include "remix/remix_native_ext.h"
#include "ui/free_camera.h"
#include <cstdint>

// The free camera's input from ImGui (ui/free_camera_input.cpp).
namespace remix::ui {
  // The keys and buttons ImGui holds, by virtual key. After ImGui::NewFrame.
  void readKeys(FreeCamera::Input &input);
  // The virtual key (runtime/key_binding.h) of a shortcut's key, or 0.
  uint8_t virtualKeyOf(remixapi_Key key);
} // namespace remix::ui
