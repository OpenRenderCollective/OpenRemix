// Textures from a Direct3D 11 host's own (remix_texture_link_ext.h, runtime/texture_link.h).
#include "api/state.h"
#include <remix/remix_texture_link_ext.h>

using namespace remix::api;

namespace {
  bool valid(const remixapi_TextureLinkCopyEXT *copy) {
    return copy && copy->structSize >= sizeof(*copy) && copy->regions && copy->regionCount;
  }
  // The checks every call shares, then the call.
  template <typename Call> remixapi_ErrorCode linkCall(Call &&call) {
    std::lock_guard lock(g_apiMutex);
    if (!g_runtime.isInitialized())
      return REMIXAPI_ERROR_CODE_NOT_INITIALIZED;
#if REMIX_METAL
    (void)call;
    return REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
#else
    try {
      return call(g_runtime);
    } catch (...) {
      return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    }
#endif
  }
} // namespace

extern "C" {

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_OpenTextureLinkEXT(const remixapi_TextureLinkInfoEXT *info,
                                                                      remixapi_TextureLinkHandle *out_link) {
  if (!info || !out_link || info->structSize < sizeof(*info) || !info->surface || !info->fence || !info->width ||
      !info->height || info->width > 16384 || info->height > 16384)
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  return linkCall([&](auto &runtime) { return runtime.openTextureLink(*info, *out_link); });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_CloseTextureLinkEXT(remixapi_TextureLinkHandle link) {
  if (!link)
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  return linkCall([&](auto &runtime) { return runtime.closeTextureLink(link); });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_CreateLinkedTextureEXT(remixapi_TextureLinkHandle link,
                                                                          const remixapi_LinkedTextureInfoEXT *info,
                                                                          const remixapi_TextureLinkCopyEXT *copy,
                                                                          remixapi_TextureHandle *out_handle) {
  // (The hash before anything is sent to the card.)
  if (!link || !info || !out_handle || info->structSize < sizeof(*info) || !info->hash || !valid(copy) ||
      info->width > 16384 || info->height > 16384)
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  return linkCall([&](auto &runtime) { return runtime.createLinkedTexture(link, *info, *copy, *out_handle); });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_UpdateLinkedTextureEXT(remixapi_TextureLinkHandle link,
                                                                          remixapi_TextureHandle handle,
                                                                          const remixapi_TextureLinkCopyEXT *copy) {
  if (!link || !handle || !valid(copy))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  return linkCall([&](auto &runtime) { return runtime.updateLinkedTexture(link, handle, *copy); });
}

} // extern "C"
