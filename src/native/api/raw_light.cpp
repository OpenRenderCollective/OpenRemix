// Raw light output for Direct3D 11 hosts (remix_raw_light_ext.h, runtime/raw_light.h).
#include "api/state.h"
#include <remix/remix_raw_light_ext.h>

#include <cmath>

using namespace remix::api;

extern "C" {

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_ConfigureRawLightEXT(const remixapi_RawLightOutputEXT *output) {
  if (output) {
    if (output->structSize < sizeof(remixapi_RawLightOutputEXT) || !output->colorTexture || !output->fence ||
        output->width < 16 || output->height < 16 || output->width > 16384 || output->height > 16384 ||
        !std::isfinite(output->colorScale) || output->colorScale < 0)
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }
  std::lock_guard lock(g_apiMutex);
  if (!g_runtime.isInitialized())
    return REMIXAPI_ERROR_CODE_NOT_INITIALIZED;
#if REMIX_METAL
  return output ? REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE : REMIXAPI_ERROR_CODE_SUCCESS;
#else
  try {
    return g_runtime.configureRawLight(output);
  } catch (...) {
    return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
  }
#endif
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_SetRawLightFrameEXT(const remixapi_RawLightFrameEXT *frame) {
  if (!frame || frame->structSize < sizeof(remixapi_RawLightFrameEXT))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  std::lock_guard lock(g_apiMutex);
  if (!g_runtime.isInitialized())
    return REMIXAPI_ERROR_CODE_NOT_INITIALIZED;
#if REMIX_METAL
  return REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
#else
  return g_runtime.setRawLightFrame(*frame);
#endif
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_GetRawLightStatusEXT(remixapi_RawLightStatusEXT *status) {
  if (!status || status->structSize < sizeof(remixapi_RawLightStatusEXT))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  std::lock_guard lock(g_apiMutex);
  if (!g_runtime.isInitialized())
    return REMIXAPI_ERROR_CODE_NOT_INITIALIZED;
#if REMIX_METAL
  const uint32_t size = status->structSize;
  *status = {};
  status->structSize = size;
  return REMIXAPI_ERROR_CODE_SUCCESS;
#else
  return g_runtime.rawLightStatus(*status);
#endif
}

} // extern "C"
