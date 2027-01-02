/*
 * OpenRemix raw light extension (Windows, Vulkan): the path traced picture as
 * linear light, written into textures a Direct3D 11 host made, so that the
 * host's own effects (bloom, colour grading, HUD) run on top of it.
 *
 * The colour is taken after denoising and upscaling, before exposure, bloom
 * and tone mapping. Depth comes with it, in the host's own convention.
 * docs/features/raw-light.md has the whole picture and the limits.
 *
 * Setup:
 *  - make the textures on the host's device with D3D11_BIND_RENDER_TARGET |
 *    D3D11_BIND_SHADER_RESOURCE, one mip, one sample, and MiscFlags
 *    D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE:
 *    colour DXGI_FORMAT_R16G16B16A16_FLOAT, depth DXGI_FORMAT_R32_FLOAT;
 *  - make a fence with ID3D11Device5::CreateFence(D3D11_FENCE_FLAG_SHARED);
 *  - pass their NT handles (IDXGIResource1::CreateSharedHandle with read and
 *    write access, ID3D11Fence::CreateSharedHandle with GENERIC_ALL). They
 *    stay the host's, which may close them when the call returns.
 *
 * Each frame:
 *  1. context->Signal(fence, wait) after the host's last read of the previous
 *     picture, then context->Flush(): an unflushed signal never arrives.
 *  2. remixapi_SetRawLightFrameEXT({wait, signal}), then Present.
 *  3. context->Wait(fence, signal), then read the textures.
 * Values rise: wait < signal, and each signal is above the one before.
 *
 * `signal` is signalled for every accepted frame, also when Present had
 * nothing to show (still loading, a minimised window, an error): the textures
 * then keep what they held. remixapi_GetRawLightStatusEXT says which frames
 * brought a picture. Only a lost device can leave a value unsignalled: stop
 * waiting once Present fails.
 */
#pragma once
#include "remix_external_ext.h"

#ifdef __cplusplus
extern "C" {
#endif

// Optional StartupInfo pNext: prefer the graphics card with this LUID
// (DXGI_ADAPTER_DESC::AdapterLuid), the one the host's Direct3D device uses.
// Textures can only be shared on one card.
#define REMIXAPI_STRUCT_TYPE_RAW_LIGHT_STARTUP_EXT ((remixapi_StructType)0x7fff1060)
typedef struct remixapi_RawLightStartupEXT {
  remixapi_StructType sType;
  const void *pNext;
  uint8_t adapterLuid[8];
} remixapi_RawLightStartupEXT;

typedef enum remixapi_RawLightDepthTypeEXT {
  // The depth buffer of a perspective projection with these planes, 0 to 1:
  // near 0 and far 1, or with `reversed` near 1 and far 0. farPlane 0: infinite.
  REMIXAPI_RAW_LIGHT_DEPTH_PLANES_EXT = 0,
  // The depth buffer of `projection` (Direct3D layout: row vectors, clip =
  // view * projection, m[row][column]; a view-projection works too). Set
  // `reversed` if it is: it says what stands for "nothing there" (0, else 1).
  REMIXAPI_RAW_LIGHT_DEPTH_PROJECTION_EXT = 1,
  // The distance along the view direction, in the host's units; farPlane where
  // nothing was hit.
  REMIXAPI_RAW_LIGHT_DEPTH_VIEW_DISTANCE_EXT = 2,
} remixapi_RawLightDepthTypeEXT;

typedef struct remixapi_RawLightDepthEXT {
  uint32_t type; // remixapi_RawLightDepthTypeEXT
  remixapi_Bool reversed;
  float nearPlane, farPlane;
  float projection[4][4];
} remixapi_RawLightDepthEXT;

typedef struct remixapi_RawLightOutputEXT {
  uint32_t structSize;    // sizeof(remixapi_RawLightOutputEXT)
  uint32_t width, height; // of both textures
  void *colorTexture;     // HANDLE, R16G16B16A16_FLOAT
  void *depthTexture;     // HANDLE, R32_FLOAT; null: no depth
  void *fence;            // HANDLE of the shared ID3D11Fence
  // The host's card; all zero: not checked. Another card than OpenRemix's is
  // refused, with both named in the log.
  uint8_t adapterLuid[8];
  remixapi_RawLightDepthEXT depth; // read with a depth texture
  // The colour is multiplied by this before it is stored (0: 1). For scenes
  // whose light passes 65504, the largest 16-bit float.
  float colorScale;
  uint32_t handleType; // remixapi_ExternalHandleTypeEXT, of all three handles
} remixapi_RawLightOutputEXT;

typedef struct remixapi_RawLightFrameEXT {
  uint32_t structSize;  // sizeof(remixapi_RawLightFrameEXT)
  uint64_t waitValue;   // OpenRemix writes once the fence has reached this
  uint64_t signalValue; // and signals this when the picture is written
  // Null: the output's. For a host whose planes change from frame to frame.
  const remixapi_RawLightDepthEXT *depth;
} remixapi_RawLightFrameEXT;

typedef struct remixapi_RawLightStatusEXT {
  uint32_t structSize;      // sizeof(remixapi_RawLightStatusEXT)
  remixapi_Bool supported;  // the device can open Direct3D 11 textures and fences
  remixapi_Bool active;     // an output is set
  remixapi_Bool windowless; // OpenRemix has no window: the output sets the picture's size
  uint32_t width, height;
  // The latest frame handed to the graphics card, and the latest that holds a
  // picture (0: none since the output was set). With asynchronous presentation
  // a frame counts here shortly after its Present returns.
  uint64_t submittedValue, writtenValue;
  // Scene light = colour texture x this (1 / colorScale). Scene light is
  // linear BT.709 in the units of the lights and emission the host gave.
  float sceneLightPerValue;
  // What OpenRemix's own tone mapping would multiply scene light by (its
  // exposure, automatic part included). Not applied to the texture.
  float exposure;
  char message[256]; // why there is no output or no picture; empty when all is well
} remixapi_RawLightStatusEXT;

// Sets the output; call again for a new size or new textures (the previous
// ones must no longer be waited on). Null: off. Between Presents, after
// Startup. Failures leave the output off and are in the log and the status.
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_ConfigureRawLightEXT(const remixapi_RawLightOutputEXT *output);
// The next Present writes the picture. Without this call it writes none and
// touches neither the textures nor the fence.
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_SetRawLightFrameEXT(const remixapi_RawLightFrameEXT *frame);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_GetRawLightStatusEXT(remixapi_RawLightStatusEXT *status);

typedef remixapi_ErrorCode(REMIXAPI_PTR *PFN_remixapi_ConfigureRawLightEXT)(const remixapi_RawLightOutputEXT *output);
typedef remixapi_ErrorCode(REMIXAPI_PTR *PFN_remixapi_SetRawLightFrameEXT)(const remixapi_RawLightFrameEXT *frame);
typedef remixapi_ErrorCode(REMIXAPI_PTR *PFN_remixapi_GetRawLightStatusEXT)(remixapi_RawLightStatusEXT *status);

#ifdef __cplusplus
}
#endif
