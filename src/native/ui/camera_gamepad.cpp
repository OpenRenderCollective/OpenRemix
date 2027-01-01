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
#include "ui/camera_gamepad.h"
#include <algorithm>
#if defined(_WIN32)
#include <windows.h>
#include <xinput.h>
#else
#include <SDL3/SDL.h>
#endif

namespace remix::ui {
  using scene::free_camera::stickResponse;
  namespace {
    constexpr std::chrono::seconds searchInterval{2};
    constexpr int triggerThreshold = 30; // of 255, XInput's

    double trigger(int value) { return std::max(value - triggerThreshold, 0) / double(255 - triggerThreshold); }

#if defined(_WIN32)
    using GetState = DWORD(WINAPI *)(DWORD, XINPUT_STATE *);
    GetState loadGetState() {
      // The library stays loaded until the process ends.
      for (const wchar_t *name : {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"})
        if (const HMODULE library = LoadLibraryExW(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
          if (const auto function = GetProcAddress(library, "XInputGetState"))
            return reinterpret_cast<GetState>(reinterpret_cast<void *>(function));
          FreeLibrary(library);
        }
      return nullptr;
    }
#endif
  } // namespace

#if defined(_WIN32)
  CameraGamepad::~CameraGamepad() = default;

  CameraGamepad::State CameraGamepad::read() {
    static const GetState getState = loadGetState();
    XINPUT_STATE input{};
    if (m_isConnected)
      m_isConnected = getState(m_index, &input) == ERROR_SUCCESS;
    const auto now = std::chrono::steady_clock::now();
    if (!m_isConnected && getState && now >= m_nextSearch) {
      m_nextSearch = now + searchInterval;
      for (DWORD index = 0; index < XUSER_MAX_COUNT && !m_isConnected; ++index) {
        m_isConnected = getState(index, &input) == ERROR_SUCCESS;
        m_index = index;
      }
    }
    State state;
    if (!m_isConnected)
      return state;
    const auto &pad = input.Gamepad;
    const auto down = [&](WORD button) { return (pad.wButtons & button) != 0 ? 1. : 0.; };
    state.leftStick = stickResponse(pad.sThumbLX / 32767., pad.sThumbLY / 32767.);
    state.rightStick = stickResponse(pad.sThumbRX / 32767., pad.sThumbRY / 32767.);
    state.leftTrigger = trigger(pad.bLeftTrigger);
    state.rightTrigger = trigger(pad.bRightTrigger);
    state.shoulders = down(XINPUT_GAMEPAD_RIGHT_SHOULDER) - down(XINPUT_GAMEPAD_LEFT_SHOULDER);
    state.dpadX = down(XINPUT_GAMEPAD_DPAD_RIGHT) - down(XINPUT_GAMEPAD_DPAD_LEFT);
    state.dpadY = down(XINPUT_GAMEPAD_DPAD_UP) - down(XINPUT_GAMEPAD_DPAD_DOWN);
    return state;
  }
#else
  CameraGamepad::~CameraGamepad() {
    // The runtime's shutdown may have ended SDL, which closes its gamepads.
    if (m_gamepad && SDL_WasInit(SDL_INIT_GAMEPAD))
      SDL_CloseGamepad(m_gamepad);
    if (m_ownsSubsystem && SDL_WasInit(SDL_INIT_GAMEPAD))
      SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
  }

  CameraGamepad::State CameraGamepad::read() {
    const auto now = std::chrono::steady_clock::now();
    if (m_gamepad && !SDL_GamepadConnected(m_gamepad)) {
      SDL_CloseGamepad(m_gamepad);
      m_gamepad = nullptr;
    }
    if (!m_gamepad && now >= m_nextSearch) {
      m_nextSearch = now + searchInterval;
      if (!SDL_WasInit(SDL_INIT_GAMEPAD))
        m_ownsSubsystem = SDL_InitSubSystem(SDL_INIT_GAMEPAD);
      int count = 0;
      if (SDL_JoystickID *ids = SDL_GetGamepads(&count)) {
        for (int i = 0; i < count && !m_gamepad; ++i)
          m_gamepad = SDL_OpenGamepad(ids[i]);
        SDL_free(ids);
      }
    }
    State state;
    m_isConnected = m_gamepad != nullptr;
    if (!m_isConnected)
      return state;
    const auto axis = [&](SDL_GamepadAxis a) { return double(SDL_GetGamepadAxis(m_gamepad, a)) / 32767; };
    const auto down = [&](SDL_GamepadButton b) { return SDL_GetGamepadButton(m_gamepad, b) ? 1. : 0.; };
    // SDL's sticks count down as positive.
    state.leftStick = stickResponse(axis(SDL_GAMEPAD_AXIS_LEFTX), -axis(SDL_GAMEPAD_AXIS_LEFTY));
    state.rightStick = stickResponse(axis(SDL_GAMEPAD_AXIS_RIGHTX), -axis(SDL_GAMEPAD_AXIS_RIGHTY));
    state.leftTrigger = trigger(int(axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER) * 255));
    state.rightTrigger = trigger(int(axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) * 255));
    state.shoulders = down(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER) - down(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
    state.dpadX = down(SDL_GAMEPAD_BUTTON_DPAD_RIGHT) - down(SDL_GAMEPAD_BUTTON_DPAD_LEFT);
    state.dpadY = down(SDL_GAMEPAD_BUTTON_DPAD_UP) - down(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
    return state;
  }
#endif
} // namespace remix::ui
