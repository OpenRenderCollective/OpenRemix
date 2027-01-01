#include "platform/host_input.h"
#if defined(_WIN32)
#include <windows.h>
#include <vector>
#endif

namespace remix {
#if defined(_WIN32)
  namespace {
    // One window at a time (one runtime a process). The host's procedure stays
    // known after detach: another program's hook may still call ours.
    std::atomic<HostInput *> activeInput = nullptr;
    std::atomic<WNDPROC> hostProcedure = nullptr;
    std::atomic<bool> isUnicode = true;

    LRESULT CALLBACK windowProcedure(HWND window, UINT message, WPARAM word, LPARAM data) {
      intptr_t result = 0;
      if (HostInput *input = activeInput; input && input->filter(window, message, word, data, result))
        return result;
      return isUnicode ? CallWindowProcW(hostProcedure, window, message, word, data)
                       : CallWindowProcA(hostProcedure, window, message, word, data);
    }

    WNDPROC currentProcedure(HWND window) {
      return reinterpret_cast<WNDPROC>(isUnicode ? GetWindowLongPtrW(window, GWLP_WNDPROC)
                                                 : GetWindowLongPtrA(window, GWLP_WNDPROC));
    }
    void setProcedure(HWND window, WNDPROC procedure) {
      const auto value = reinterpret_cast<LONG_PTR>(procedure);
      isUnicode ? SetWindowLongPtrW(window, GWLP_WNDPROC, value) : SetWindowLongPtrA(window, GWLP_WNDPROC, value);
    }

    constexpr USHORT genericPage = 1, mouseUsage = 2;

    // Which window gets the raw mouse: false when nobody asked for it.
    bool findRawMouse(HWND &target) {
      UINT count = 0;
      GetRegisteredRawInputDevices(nullptr, &count, sizeof(RAWINPUTDEVICE));
      std::vector<RAWINPUTDEVICE> devices(count);
      if (!count || GetRegisteredRawInputDevices(devices.data(), &count, sizeof(RAWINPUTDEVICE)) == UINT(-1))
        return false;
      for (const auto &device : devices)
        if (device.usUsagePage == genericPage && device.usUsage == mouseUsage) {
          target = device.hwndTarget;
          return true;
        }
      return false;
    }
  } // namespace

  bool HostInput::attach(void *handle) {
    const auto window = static_cast<HWND>(handle);
    DWORD process = 0;
    if (m_window || activeInput || !GetWindowThreadProcessId(window, &process) || process != GetCurrentProcessId())
      return false;
    isUnicode = IsWindowUnicode(window) != FALSE;
    const WNDPROC procedure = currentProcedure(window);
    if (!procedure)
      return false;
    // Still in place after a detach that found another hook on top of it.
    if (procedure != windowProcedure) {
      hostProcedure = procedure;
      setProcedure(window, windowProcedure);
    }
    m_window = window;
    activeInput = this;
    return true;
  }

  void HostInput::detach() {
    if (!m_window)
      return;
    m_holdsMessages = m_holdsMouse = false;
    unregisterRawMouse();
    activeInput = nullptr;
    const auto window = static_cast<HWND>(m_window);
    if (IsWindow(window) && currentProcedure(window) == windowProcedure)
      setProcedure(window, hostProcedure);
    m_window = nullptr;
  }

  void HostInput::registerRawMouse() {
    HWND target = nullptr;
    if (findRawMouse(target)) {
      m_usesRaw = !target || target == m_window;
      return;
    }
    const RAWINPUTDEVICE device{genericPage, mouseUsage, 0, static_cast<HWND>(m_window)};
    m_usesRaw = m_registeredRaw = RegisterRawInputDevices(&device, 1, sizeof(device)) != FALSE;
  }

  void HostInput::unregisterRawMouse() {
    HWND target = nullptr;
    // Not if the host has asked for the raw mouse itself meanwhile.
    if (m_registeredRaw && findRawMouse(target) && target == m_window) {
      const RAWINPUTDEVICE device{genericPage, mouseUsage, RIDEV_REMOVE, nullptr};
      RegisterRawInputDevices(&device, 1, sizeof(device));
    }
    m_registeredRaw = m_usesRaw = false;
  }

  void HostInput::holdMouse(bool hold, float &x, float &y) {
    x = y = 0;
    if (!m_window || (!hold && !m_holdsMouse))
      return;
    if (hold && !m_holdsMouse) {
      POINT cursor{};
      GetCursorPos(&cursor);
      m_cursorX = cursor.x;
      m_cursorY = cursor.y;
      m_rawX = m_rawY = 0;
      registerRawMouse();
      m_holdsMouse = true;
      return;
    }
    const int32_t rawX = m_rawX.exchange(0), rawY = m_rawY.exchange(0);
    POINT cursor{};
    if (m_usesRaw) {
      x = float(rawX);
      y = float(rawY);
    } else if (GetCursorPos(&cursor)) {
      x = float(cursor.x - m_cursorX);
      y = float(cursor.y - m_cursorY);
    }
    SetCursorPos(m_cursorX, m_cursorY);
    if (!hold) {
      m_holdsMouse = false;
      unregisterRawMouse();
    }
  }

  bool HostInput::filter(void *window, uint32_t message, uintptr_t word, intptr_t data, intptr_t &result) {
    if (message == WM_INPUT && (m_holdsMouse || m_holdsMessages)) {
      RAWINPUT input{};
      UINT size = sizeof(input);
      const auto read =
          GetRawInputData(reinterpret_cast<HRAWINPUT>(data), RID_INPUT, &input, &size, sizeof(RAWINPUTHEADER));
      if (read == UINT(-1))
        return false;
      bool holds = false;
      if (input.header.dwType == RIM_TYPEMOUSE) {
        // Tablets and remote desktops send places instead of movement.
        if (m_holdsMouse && !(input.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
          m_rawX += input.data.mouse.lLastX;
          m_rawY += input.data.mouse.lLastY;
        }
        constexpr USHORT releases = RI_MOUSE_LEFT_BUTTON_UP | RI_MOUSE_RIGHT_BUTTON_UP | RI_MOUSE_MIDDLE_BUTTON_UP |
                                    RI_MOUSE_BUTTON_4_UP | RI_MOUSE_BUTTON_5_UP;
        holds = !(input.data.mouse.usButtonFlags & releases);
      } else if (input.header.dwType == RIM_TYPEKEYBOARD) {
        holds = !(input.data.keyboard.Flags & RI_KEY_BREAK);
      }
      if (!holds || !m_holdsMessages)
        return false;
      // Frees the message's data.
      result = DefWindowProcW(static_cast<HWND>(window), message, word, data);
      return true;
    }
    if (message == WM_SETCURSOR && m_holdsMouse && LOWORD(data) == HTCLIENT) {
      SetCursor(nullptr);
      result = TRUE;
      return true;
    }
    if (!m_holdsMessages)
      return false;
    switch (message) {
    case WM_SYSKEYDOWN:
      if (word == VK_F4)
        return false;
      [[fallthrough]];
    case WM_KEYDOWN:
    case WM_CHAR:
    case WM_SYSCHAR:
    case WM_UNICHAR:
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONDBLCLK:
    case WM_XBUTTONDOWN:
    case WM_XBUTTONDBLCLK:
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
      result = 0;
      return true;
    default:
      return false;
    }
  }
#else
  bool HostInput::attach(void *) { return false; }
  void HostInput::detach() {}
  void HostInput::holdMouse(bool, float &x, float &y) { x = y = 0; }
  bool HostInput::filter(void *, uint32_t, uintptr_t, intptr_t, intptr_t &) { return false; }
#endif
} // namespace remix
