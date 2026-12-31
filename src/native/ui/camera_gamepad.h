/*
 * Copyright (c) 2026, NVIDIA CORPORATION. All rights reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */
#pragma once
#include "scene/free_camera_math.h"
#include <chrono>

struct SDL_Gamepad;

namespace remix::ui {
  // A gamepad for the free camera: XInput on Windows (and Wine), which leaves
  // the game's own use of it alone; SDL's gamepads elsewhere.
  class CameraGamepad {
  public:
    CameraGamepad() = default;
    ~CameraGamepad();
    CameraGamepad(const CameraGamepad &) = delete;
    CameraGamepad &operator=(const CameraGamepad &) = delete;

    struct State {
      // To the right and up, from -1 to 1, without the dead zone.
      scene::free_camera::StickPosition leftStick, rightStick;
      double leftTrigger = 0, rightTrigger = 0;   // 0 to 1
      double shoulders = 0, dpadX = 0, dpadY = 0; // -1, 0 or 1: right and up are 1
    };
    // The first connected gamepad's state, all zero without one.
    State read();
    // Whether the last read found one.
    bool isConnected() const { return m_isConnected; }

  private:
    bool m_isConnected = false;
#if defined(_WIN32)
    unsigned long m_index = 0;
#else
    SDL_Gamepad *m_gamepad = nullptr;
    bool m_ownsSubsystem = false;
#endif
    // Asking for a missing gamepad is slow, so it happens only now and then.
    std::chrono::steady_clock::time_point m_nextSearch;
  };
} // namespace remix::ui
