/*
 * OpenRemix texture link extension (Windows, Vulkan): textures a Direct3D 11
 * host already has in the card's memory, used by the renderer without a trip
 * through main memory. docs/features/texture-link.md explains when to use it
 * and when remixapi_CreateTexture is the better way.
 *
 * A game's texture can rarely be shared itself: sharing has to be asked for
 * when it is made, and block compressed textures cannot be shared at all. So
 * the host copies through a small surface of its own that both sides open:
 *
 * At startup chain remixapi_StartupAdapterEXT (remix_external_ext.h), so that
 * OpenRemix runs on the host's card.
 *
 * Setup, once (a few links let several textures be on their way at a time):
 *  - a texture on the host's device with D3D11_USAGE_DEFAULT,
 *    D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, one mip, one
 *    sample, and MiscFlags D3D11_RESOURCE_MISC_SHARED |
 *    D3D11_RESOURCE_MISC_SHARED_NTHANDLE, in one of the formats below;
 *  - a fence from ID3D11Device5::CreateFence(0, D3D11_FENCE_FLAG_SHARED);
 *  - remixapi_OpenTextureLinkEXT with their NT handles
 *    (IDXGIResource1::CreateSharedHandle with read and write access,
 *    ID3D11Fence::CreateSharedHandle with GENERIC_ALL). They stay the host's,
 *    which may close them when the call returns.
 *
 * Each texture:
 *  1. context->Wait(fence, the last signalValue given for this link), so that
 *     the surface is free (nothing the first time).
 *  2. CopySubresourceRegion each mip into its own place on the surface. One
 *     texel of the surface holds one 4x4 block of a block compressed texture,
 *     else one texel.
 *  3. context->Signal(fence, waitValue), then context->Flush(): without the
 *     flush the renderer's queue waits for a signal that never arrives.
 *  4. remixapi_CreateLinkedTextureEXT or remixapi_UpdateLinkedTextureEXT.
 * Values rise over the life of a fence: waitValue < signalValue, and each
 * waitValue is above the signalValue before it.
 *
 * The renderer copies the texels into an image of its own. The game may
 * change, stream or release its texture at any time.
 *
 * When a call fails nothing was sent to the card: signalValue is not
 * signalled, and the surface is free at once.
 */
#pragma once
#include "remix_external_ext.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct remixapi_TextureLink_T *remixapi_TextureLinkHandle;

// The surface's DXGI_FORMAT. What counts is the size of a texel: it must be
// that of a texel or block of the textures sent through it.
typedef enum remixapi_TextureLinkSurfaceFormatEXT {
  REMIXAPI_TEXTURE_LINK_R32G32B32A32_UINT_EXT = 3,   // 16 bytes: BC3, BC5, BC6H, BC7
  REMIXAPI_TEXTURE_LINK_R16G16B16A16_FLOAT_EXT = 10, // 8 bytes: RGBA16F (and BC1, BC4)
  REMIXAPI_TEXTURE_LINK_R16G16B16A16_UINT_EXT = 12,  // 8 bytes: BC1, BC4
  REMIXAPI_TEXTURE_LINK_R8G8B8A8_UNORM_EXT = 28,     // 4 bytes: RGBA8
  REMIXAPI_TEXTURE_LINK_B8G8R8A8_UNORM_EXT = 87      // 4 bytes: BGRA8
} remixapi_TextureLinkSurfaceFormatEXT;

typedef struct remixapi_TextureLinkInfoEXT {
  uint32_t structSize;    // sizeof(remixapi_TextureLinkInfoEXT); see remix_external_ext.h
  uint32_t width, height; // the surface, in its own texels
  uint32_t surfaceFormat; // remixapi_TextureLinkSurfaceFormatEXT
  void *surface;          // NT handle
  void *fence;            // NT handle
  // DXGI_ADAPTER_DESC::AdapterLuid of the host's card, or zero. Textures can
  // only be shared on one card: another one is refused with a clear message.
  uint8_t adapterLuid[8];
  uint32_t handleType; // remixapi_ExternalHandleTypeEXT, of both handles
} remixapi_TextureLinkInfoEXT;

// A whole mip level, and where its first texel or block lies on the surface.
typedef struct remixapi_TextureLinkRegionEXT {
  uint32_t mipLevel;
  uint32_t x, y;
} remixapi_TextureLinkRegionEXT;

typedef struct remixapi_TextureLinkCopyEXT {
  uint32_t structSize;
  uint32_t regionCount;
  const remixapi_TextureLinkRegionEXT *regions;
  uint64_t waitValue, signalValue;
  // The texture's average, 0 to 1 as its texels are stored. The renderer never
  // sees the texels on the processor: an emissive surface lights the scene by
  // this colour. Zero: none (it is still seen glowing, but lights nothing).
  float average[4];
} remixapi_TextureLinkCopyEXT;

typedef struct remixapi_LinkedTextureInfoEXT {
  uint32_t structSize;
  uint64_t hash;          // as remixapi_TextureInfo::hash
  remixapi_Format format; // R8G8B8A8, B8G8R8A8, R16G16B16A16_SFLOAT_EXT, BC1, BC3, BC4, BC5, BC6H or BC7
  uint32_t width, height, mipLevels;
  // Every texel's alpha is 1. Without it the renderer tests alpha wherever a
  // material asks for it. (BC1_RGB, BC4, BC5 and BC6H have none: always opaque.)
  remixapi_Bool opaque;
} remixapi_LinkedTextureInfoEXT;

// Opens a surface and a fence. FEATURE_UNAVAILABLE: not on this system or
// driver, not this type of handle, or from another card (the log says which);
// use CreateTexture.
typedef remixapi_ErrorCode(REMIXAPI_PTR *PFN_remixapi_OpenTextureLinkEXT)(const remixapi_TextureLinkInfoEXT *info,
                                                                          remixapi_TextureLinkHandle *out_link);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_OpenTextureLinkEXT(const remixapi_TextureLinkInfoEXT *info,
                                                                      remixapi_TextureLinkHandle *out_link);

// Closes a link. Copies on their way still finish; its textures stay.
typedef remixapi_ErrorCode(REMIXAPI_PTR *PFN_remixapi_CloseTextureLinkEXT)(remixapi_TextureLinkHandle link);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_CloseTextureLinkEXT(remixapi_TextureLinkHandle link);

// Makes a texture from the surface. `copy` names every mip level once. The
// handle and hash are used as those of CreateTexture, and DestroyTexture
// releases it. Another mip count or size: make it again under the same hash.
typedef remixapi_ErrorCode(REMIXAPI_PTR *PFN_remixapi_CreateLinkedTextureEXT)(
    remixapi_TextureLinkHandle link, const remixapi_LinkedTextureInfoEXT *info,
    const remixapi_TextureLinkCopyEXT *copy, remixapi_TextureHandle *out_handle);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_CreateLinkedTextureEXT(remixapi_TextureLinkHandle link,
                                                                          const remixapi_LinkedTextureInfoEXT *info,
                                                                          const remixapi_TextureLinkCopyEXT *copy,
                                                                          remixapi_TextureHandle *out_handle);

// New texels for some or all levels of such a texture (a screen, a menu).
// Frames already on the card keep the old ones. The scene counts as changed.
typedef remixapi_ErrorCode(REMIXAPI_PTR *PFN_remixapi_UpdateLinkedTextureEXT)(remixapi_TextureLinkHandle link,
                                                                              remixapi_TextureHandle handle,
                                                                              const remixapi_TextureLinkCopyEXT *copy);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_UpdateLinkedTextureEXT(remixapi_TextureLinkHandle link,
                                                                          remixapi_TextureHandle handle,
                                                                          const remixapi_TextureLinkCopyEXT *copy);

#ifdef __cplusplus
}
#endif
