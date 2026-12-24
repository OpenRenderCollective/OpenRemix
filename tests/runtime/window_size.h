#pragma once
// Apart from prepared.h: windows.h defines names other tests use.
#include <remix/remix_c.h>
#include <cstdio>
#include <cstdlib>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace remix::test {
  // A window of this size to render to. Windows' startup info has no size, only
  // a window: one of the test's own, without a border, so that its client area
  // is exactly that many pixels.
  inline void windowSize(remixapi_StartupInfo &startup, unsigned width, unsigned height) {
#ifdef _WIN32
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSW type{};
    type.lpfnWndProc = DefWindowProcW;
    type.hInstance = GetModuleHandleW(nullptr);
    type.lpszClassName = L"RemixTestWindow";
    RegisterClassW(&type);
    startup.hwnd = CreateWindowExW(0, type.lpszClassName, L"Remix test", WS_POPUP | WS_VISIBLE, 0, 0, int(width),
                                   int(height), nullptr, nullptr, type.hInstance, nullptr);
    if (!startup.hwnd) {
      std::fprintf(stderr, "No test window: error %lu\n", GetLastError());
      std::exit(1);
    }
#else
    startup.windowWidth = width;
    startup.windowHeight = height;
#endif
  }
} // namespace remix::test
