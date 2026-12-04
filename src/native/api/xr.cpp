// OpenXR session for host modules (remix_xr_ext.h, runtime/xr_session.h).
#include "api/state.h"
#include <remix/remix_xr_ext.h>

#include <cmath>

using namespace remix::api;

extern "C" {

REMIXAPI uint32_t REMIXAPI_CALL remixapi_XrIsActiveEXT(void) {
  std::lock_guard lock(g_apiMutex);
  return g_runtime.isInitialized() && g_runtime.xrActive() ? 1u : 0u;
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_XrGetHandlesEXT(remixapi_XrHandlesEXT *handles) {
  if (!handles || handles->structSize < sizeof(remixapi_XrHandlesEXT))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  std::lock_guard lock(g_apiMutex);
  if (!g_runtime.isInitialized())
    return REMIXAPI_ERROR_CODE_NOT_INITIALIZED;
  return g_runtime.xrHandles(*handles);
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_XrClaimSessionEXT(uint32_t *renewed) {
  std::lock_guard lock(g_apiMutex);
  if (!g_runtime.isInitialized())
    return REMIXAPI_ERROR_CODE_NOT_INITIALIZED;
  bool fresh = false;
  const auto status = g_runtime.xrClaimSession(fresh);
  if (renewed)
    *renewed = fresh ? 1u : 0u;
  return status;
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_XrBeginFrameEXT(remixapi_XrFrameEXT *frame) {
  if (!frame || frame->structSize < sizeof(remixapi_XrFrameEXT))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  std::lock_guard lock(g_apiMutex);
  if (!g_runtime.isInitialized())
    return REMIXAPI_ERROR_CODE_NOT_INITIALIZED;
  return g_runtime.xrBeginFrame(*frame);
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_XrSetUnitsPerMeterEXT(float unitsPerMeter) {
  if (!(unitsPerMeter > 0) || !(unitsPerMeter < 1e6f))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  std::lock_guard lock(g_apiMutex);
  g_runtime.xrSetUnitsPerMeter(unitsPerMeter);
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_XrSetUiLayerEXT(const remixapi_XrUiLayerEXT *layer) {
  if (!layer || layer->structSize < sizeof(remixapi_XrUiLayerEXT))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  for (float v : layer->pose)
    if (!std::isfinite(v))
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  if (!(layer->width > 0) || !(layer->width < 1000))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  std::lock_guard lock(g_apiMutex);
  if (!g_runtime.xrActive())
    return REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
  g_runtime.xrSetUiLayer(*layer);
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_XrRecenterEXT(void) {
  std::lock_guard lock(g_apiMutex);
  if (!g_runtime.xrActive())
    return REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
  g_runtime.xrRecenter();
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

} // extern "C"
