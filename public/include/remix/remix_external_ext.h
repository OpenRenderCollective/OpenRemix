/*
 * What the OpenRemix extensions that share textures and fences with a host's
 * own renderer have in common: remix_raw_light_ext.h (the picture goes to the
 * host) and remix_texture_link_ext.h (the host's textures come to OpenRemix).
 *
 * Their structures begin with structSize, the size the host was built with.
 * New fields are only added at the end, and zero means what it was before
 * them: a shorter structure from an older host is accepted, and of a longer
 * one from a newer host the unknown end is not read (nor written).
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

// Optional StartupInfo pNext: prefer this graphics card, the one the host's
// own device is on. Textures can only be shared on one card. Without it, or
// when no usable card fits, OpenRemix takes the best one (and says so).
// Give what the host knows and leave the other zero; with both, both count.
#define REMIXAPI_STRUCT_TYPE_STARTUP_ADAPTER_EXT ((remixapi_StructType)0x7fff1061)
typedef struct remixapi_StartupAdapterEXT {
  remixapi_StructType sType;
  const void *pNext;
  uint8_t luid[8];  // DXGI_ADAPTER_DESC::AdapterLuid, VkPhysicalDeviceIDProperties::deviceLUID; only Windows has it
  uint8_t uuid[16]; // VkPhysicalDeviceIDProperties::deviceUUID, GL_DEVICE_UUID_EXT
} remixapi_StartupAdapterEXT;

#ifdef __cplusplus
}
#endif
