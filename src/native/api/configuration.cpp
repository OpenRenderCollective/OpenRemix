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
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

#include "api/state.h"
#include "api/entrypoints.h"
#include "runtime/settings.h"
#include <SDL3/SDL.h>
#include <cstring>
#include <set>
#include <string>

namespace remix::api {
  // A setting that has no effect is named in the log, once: legacy names
  // answer success, so a host cannot tell from the result. (Under g_apiMutex.)
  static void reportUnused(const char *key, const char *value) {
    static std::set<std::string> reported;
    if (reported.size() >= 4096 || !reported.emplace(key).second)
      return;
    if (!config::known(key))
      SDL_Log("OpenRemix setting unknown, it does nothing: %s = %.120s", key, value);
    else
      SDL_Log("OpenRemix setting not taken, the value or this way of setting it is not accepted: %s = %.120s", key,
              value);
  }

  // The settings that SetConfigVariable hands on, besides the backend's own.
  static bool settable(const char *key) {
    const bool clearColor =
        std::strlen(key) == 23 && std::strncmp(key, "rtx.native.clearColor.", 22) == 0 && std::strchr("rgba", key[22]);
    return std::strcmp(key, "rtx.native.vsync") == 0 || clearColor ||
           std::strcmp(key, "rtx.native.textures.keepCompressed") == 0 ||
           std::strcmp(key, "rtx.native.capture.retainTextureData") == 0 || std::strcmp(key, "rtx.zUp") == 0 ||
           std::strcmp(key, "rtx.enableReplacementAssets") == 0 || std::strcmp(key, "rtx.native.vramStatistics") == 0 ||
           std::strcmp(key, "rtx.native.meshes.refreshInPlace") == 0 ||
           std::strcmp(key, "rtx.native.hostPasses") == 0 ||
           std::strcmp(key, "rtx.native.scene.persistentStatic") == 0 ||
           std::strcmp(key, "rtx.native.scene.modTextureIdleSeconds") == 0 ||
           std::strcmp(key, "rtx.native.scene.enabled") == 0 ||
           std::strcmp(key, "rtx.native.scene.blendedCutouts") == 0 ||
           std::strcmp(key, "rtx.native.scene.rasterVisibilityCulling") == 0 ||
           std::strcmp(key, "rtx.native.scene.persistentStaticValidation") == 0 ||
           std::strcmp(key, "rtx.native.asyncPresent") == 0 || std::strcmp(key, "rtx.native.hdr") == 0 ||
           std::strcmp(key, "rtx.native.hdrPeakNits") == 0 || std::strcmp(key, "rtx.native.hdrPaperWhiteNits") == 0 ||
           std::strcmp(key, "rtx.native.hdrUiNits") == 0 || std::strcmp(key, "rtx.native.frameGeneration") == 0 ||
           std::strcmp(key, "rtx.native.frameGenerationBackend") == 0 ||
           std::strcmp(key, "rtx.native.frameGenerationFrames") == 0 ||
           std::strcmp(key, "rtx.native.lowLatency") == 0 || std::strcmp(key, "rtx.native.gpuPassTimers") == 0 ||
           std::strcmp(key, "rtx.native.xr.resolution") == 0 || std::strcmp(key, "rtx.native.xr.forwardStereo") == 0 ||
           std::strncmp(key, "rtx.native.sky.", 15) == 0 || std::strncmp(key, "rtx.native.particles.", 21) == 0 ||
           std::strncmp(key, "rtx.native.physics.", 19) == 0 || std::strncmp(key, "rtx.atmosphere.", 15) == 0 ||
           std::strncmp(key, "rtx.displacement.", 17) == 0;
  }

  // unused: accepted for compatibility, but nothing reads it.
  static remixapi_ErrorCode setVariable(const char *key, const char *value, bool &unused) {
    if (std::strcmp(key, "rtx.native.backend") == 0)
      return g_runtime.selectBackend(value);
    if (std::strncmp(key, "rtx.native.pathtrace.", 21) == 0)
      return g_runtime.configureTracing(key + 21, value);
    if (std::strncmp(key, "rtx.native.forward.", 19) == 0 || settable(key))
      return g_runtime.configureSetting(key, value);
    // Recognized legacy renderer namespace: accepted but ignored by the unlit renderer.
    unused = true;
    return std::strncmp(key, "rtx.", 4) == 0 ? REMIXAPI_ERROR_CODE_SUCCESS : REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
  }

  remixapi_ErrorCode REMIXAPI_CALL setConfigVariable(const char *key, const char *value) {
    if (!key || !*key || !value) {
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    }
    std::lock_guard lock(g_apiMutex);
    if (!g_runtime.isInitialized()) {
      return REMIXAPI_ERROR_CODE_NOT_INITIALIZED;
    }
    bool unused = false;
    const auto result = setVariable(key, value, unused);
    if (unused || result == REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS)
      reportUnused(key, value);
    return result;
  }

} // namespace remix::api

using namespace remix::api;

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_QueryConfigVariableEXT(const char *key) {
  if (!key || !*key)
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  if (!std::strcmp(key, "rtx.native.pathtrace.sharcReset"))
    return REMIXAPI_ERROR_CODE_SUCCESS;
  const bool taken = !std::strcmp(key, "rtx.native.backend") || !std::strncmp(key, "rtx.native.pathtrace.", 21) ||
                     !std::strncmp(key, "rtx.native.forward.", 19) || settable(key);
  return taken && remix::config::known(key) ? REMIXAPI_ERROR_CODE_SUCCESS : REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_SetConfigDefaultEXT(const char *key, const char *value) {
  if (!key || !*key || !value)
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  std::lock_guard lock(g_apiMutex);
  if (!g_runtime.isInitialized())
    return REMIXAPI_ERROR_CODE_NOT_INITIALIZED;
  if (std::strncmp(key, "rtx.native.", 11) != 0) {
    // Legacy renderer namespaces: accepted and ignored, as SetConfigVariable.
    reportUnused(key, value);
    return std::strncmp(key, "rtx.", 4) == 0 ? REMIXAPI_ERROR_CODE_SUCCESS : REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
  }
  const auto result = g_runtime.configureDefault(key, value);
  if (result == REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS)
    reportUnused(key, value);
  return result;
}
