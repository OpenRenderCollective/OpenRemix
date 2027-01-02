/*
 * What the OpenRemix extensions that share textures and fences with a host's
 * own renderer have in common: remix_raw_light_ext.h (the picture goes to the
 * host) and remix_texture_link_ext.h (the host's textures come to OpenRemix).
 */
#pragma once
#include "remix_c.h"

#ifdef __cplusplus
extern "C" {
#endif

// What kind of handle a host passes for its textures. Another value than
// these is refused with FEATURE_UNAVAILABLE and a message in the log, so
// that other graphics APIs can get values of their own later.
typedef enum remixapi_ExternalHandleTypeEXT {
  // Windows NT handles of Direct3D 11 textures (D3D11_RESOURCE_MISC_SHARED |
  // D3D11_RESOURCE_MISC_SHARED_NTHANDLE), and of an ID3D11Fence.
  REMIXAPI_EXTERNAL_HANDLE_D3D11_EXT = 0,
} remixapi_ExternalHandleTypeEXT;

#ifdef __cplusplus
}
#endif
