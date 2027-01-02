// Raw light output for Direct3D 11 hosts (remix_raw_light_ext.h, runtime/raw_light.h).
#include "api/sized.h"
#include "api/state.h"
#include <remix/remix_raw_light_ext.h>

#include <cmath>

using namespace remix::api;

extern "C" {

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_ConfigureRawLightEXT(const remixapi_RawLightOutputEXT *output) {
  remixapi_RawLightOutputEXT given;
  if (output) {
    if (!readSized(output, REMIX_FIRST_SIZE(remixapi_RawLightOutputEXT, colorScale), given) || !given.colorTexture ||
        !given.fence || given.width < 16 || given.height < 16 || given.width > 16384 || given.height > 16384 ||
        !std::isfinite(given.colorScale) || given.colorScale < 0)
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }
  std::lock_guard lock(g_apiMutex);
  if (!g_runtime.isInitialized())
    return REMIXAPI_ERROR_CODE_NOT_INITIALIZED;
#if REMIX_METAL
  return output ? REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE : REMIXAPI_ERROR_CODE_SUCCESS;
#else
  try {
    return g_runtime.configureRawLight(output ? &given : nullptr);
  } catch (...) {
    return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
  }
#endif
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_SetRawLightFrameEXT(const remixapi_RawLightFrameEXT *frame) {
  remixapi_RawLightFrameEXT given;
  if (!readSized(frame, REMIX_FIRST_SIZE(remixapi_RawLightFrameEXT, depth), given))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  std::lock_guard lock(g_apiMutex);
  if (!g_runtime.isInitialized())
    return REMIXAPI_ERROR_CODE_NOT_INITIALIZED;
#if REMIX_METAL
  return REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
#else
  return g_runtime.setRawLightFrame(given);
#endif
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_GetRawLightStatusEXT(remixapi_RawLightStatusEXT *status) {
  if (!status || status->structSize < REMIX_FIRST_SIZE(remixapi_RawLightStatusEXT, message))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  std::lock_guard lock(g_apiMutex);
  if (!g_runtime.isInitialized())
    return REMIXAPI_ERROR_CODE_NOT_INITIALIZED;
#if REMIX_METAL
  writeSized(remixapi_RawLightStatusEXT{}, *status);
  return REMIXAPI_ERROR_CODE_SUCCESS;
#else
  remixapi_RawLightStatusEXT full{};
  const remixapi_ErrorCode result = g_runtime.rawLightStatus(full);
  if (result == REMIXAPI_ERROR_CODE_SUCCESS)
    writeSized(full, *status);
  return result;
#endif
}

} // extern "C"
