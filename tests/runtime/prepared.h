#pragma once
#include "api/state.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <thread>

namespace remix::test {
  // The runtime reads its diagnostic variables with getenv. On Windows that is
  // the C runtime's copy of the environment, which SDL's setter does not change.
  inline void setEnvironment(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
  }
  inline void clearEnvironment(const char *name) {
#ifdef _WIN32
    _putenv_s(name, "");
#else
    unsetenv(name);
#endif
  }
  inline thread_local bool lastFrameWaited = false;
  // Image/history tests count frames of the activated configuration. Keep
  // submitting and processing input while its replacement is being prepared.
  // Runtime responsiveness tests deliberately use unwrapped frame submission.
  // (The first preparation after a shader or driver change compiles for up to
  // ten minutes.)
  template <class F> auto preparedFrame(F submit) {
#ifdef _WIN32
    // A failed check exits with the runtime running: shut down before the
    // destructors of its static objects, as the runtime itself does elsewhere
    // (remixapi_Startup), or the exit crashes over the check's own result.
    static const int atExit = std::atexit([] { remixapi_Shutdown(); });
    (void)atExit;
#endif
    return [submit](auto &&...args) mutable {
      bool waited = false;
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1200);
      for (;;) {
        submit(args...);
        const auto status = api::g_runtime.preparationStatus();
        if (!status.failure.empty()) {
          std::fprintf(stderr, "Preparation failed: %s\n", status.failure.c_str());
          std::exit(1);
        }
        if (!status.pending) {
          lastFrameWaited = waited;
          return;
        }
        waited = true;
        if (std::chrono::steady_clock::now() > deadline) {
          std::fprintf(stderr, "Configuration did not finish preparing\n");
          std::exit(1);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    };
  }
// Drain the requested image without submitting another scene frame.
inline remixapi_ErrorCode waitForScreenshot(remixapi_Interface &api, const char *path,
                                             std::filesystem::file_time_type previous) {
  std::error_code error;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (std::chrono::steady_clock::now() < deadline) {
    if (const auto status = api.PumpEvents(); status) return status;
    const auto written = std::filesystem::last_write_time(path, error);
    if (!error && written != previous) return REMIXAPI_ERROR_CODE_SUCCESS;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  std::fprintf(stderr, "Screenshot did not complete: %s\n", path);
  return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
}

template <class F>
remixapi_ErrorCode requestScreenshot(remixapi_Interface &api, const char *path,
                                     F &&frame, std::filesystem::file_time_type *previous = nullptr) {
  // Without `previous` the image is written when this returns; with it the
  // caller submits what it needs to first, then waits for it itself.
  const bool wait = !previous;
  std::filesystem::file_time_type before;
  if (wait) previous = &before;
  auto notePreviousWrite = [&] {
    std::error_code error;
    *previous = std::filesystem::last_write_time(path, error);
  };
  notePreviousWrite();
  auto result = api.RequestPresentedScreenshot(path);
  if (result)
    return result;
  frame();
  // Preserve first-frame motion diagnostics when no preparation was needed.
  // If preparation drew a panel over that frame, recapture the activated path.
  if (lastFrameWaited) {
    // The writer can still be encoding the preparation frame. Drain it so
    // its file timestamp cannot be mistaken for the recapture's timestamp.
    {
      const auto ready = waitForScreenshot(api, path, *previous);
      if (ready) return ready;
    }
    notePreviousWrite();
    result = api.RequestPresentedScreenshot(path);
    if (!result)
      frame();
  }
  if (!result && wait) return waitForScreenshot(api, path, *previous);
  return result;
}

} // namespace remix::test
