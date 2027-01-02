// Textures from a Direct3D 11 host's own (remix_texture_link_ext.h, runtime/texture_link.h).
#include "api/sized.h"
#include "api/state.h"
#include <remix/remix_texture_link_ext.h>

using namespace remix::api;

namespace {
  bool readCopy(const remixapi_TextureLinkCopyEXT *copy, remixapi_TextureLinkCopyEXT &out) {
    return readSized(copy, REMIX_FIRST_SIZE(remixapi_TextureLinkCopyEXT, average), out) && out.regions &&
           out.regionCount;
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
  remixapi_TextureLinkInfoEXT given;
  if (!readSized(info, REMIX_FIRST_SIZE(remixapi_TextureLinkInfoEXT, adapterLuid), given) || !out_link ||
      !given.surface || !given.fence || !given.width || !given.height || given.width > 16384 || given.height > 16384)
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  return linkCall([&](auto &runtime) { return runtime.openTextureLink(given, *out_link); });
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
  remixapi_LinkedTextureInfoEXT texture;
  remixapi_TextureLinkCopyEXT values;
  if (!link || !out_handle || !readSized(info, REMIX_FIRST_SIZE(remixapi_LinkedTextureInfoEXT, opaque), texture) ||
      !texture.hash || !readCopy(copy, values) || texture.width > 16384 || texture.height > 16384)
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  return linkCall([&](auto &runtime) { return runtime.createLinkedTexture(link, texture, values, *out_handle); });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_UpdateLinkedTextureEXT(remixapi_TextureLinkHandle link,
                                                                          remixapi_TextureHandle handle,
                                                                          const remixapi_TextureLinkCopyEXT *copy) {
  remixapi_TextureLinkCopyEXT values;
  if (!link || !handle || !readCopy(copy, values))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  return linkCall([&](auto &runtime) { return runtime.updateLinkedTexture(link, handle, values); });
}

} // extern "C"
