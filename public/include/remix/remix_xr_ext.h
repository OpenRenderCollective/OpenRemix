/*
 * OpenRemix OpenXR extension: the runtime's XR session, for a host module
 * that drives the head (input, hands, the host's camera) while OpenRemix
 * renders and submits the eyes.
 *
 * With rtx.native.xr.enable (or REMIX_XR=1) the runtime creates the OpenXR
 * instance and session itself, on its Vulkan device, and traces the world
 * once as a center view that it resolves into both eyes. A module that would
 * otherwise create its own session (GMXR's gmcl_vrmod) instead:
 *
 *  - takes the handles from remixapi_XrGetHandlesEXT and resolves every xr*
 *    function through the returned xrGetInstanceProcAddr (the same loader);
 *  - creates and attaches its action sets on that session (OpenRemix attaches
 *    none) and syncs actions as usual;
 *  - calls remixapi_XrBeginFrameEXT once per game frame, before the game's
 *    view is set up, and places the game's camera at the returned head pose.
 *    OpenRemix then derives the eyes from that camera and ends the frame at
 *    the next Present. It submits no swapchains of its own.
 *
 * The game should render single-threaded (Garry's Mod: gmod_mcore_test 0,
 * mat_queue_mode 0), so that a frame's begin and its Present stay paired.
 */
#pragma once
#include "remix_c.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct remixapi_XrHandlesEXT {
  uint32_t structSize;      // sizeof(remixapi_XrHandlesEXT)
  uint64_t instance;        // XrInstance
  uint64_t session;         // XrSession
  uint64_t systemId;        // XrSystemId
  uint64_t space;           // XrSpace (LOCAL) the poses are in
  void *getInstanceProcAddr; // PFN_xrGetInstanceProcAddr
  uint32_t eyeWidth, eyeHeight;
  // The instance's enabled extensions (XR_KHR_vulkan_enable2 and, where the
  // runtime has them: the performance counter / timespec time conversion,
  // XR_EXT_hand_tracking, XR_EXT_eye_gaze_interaction,
  // XR_HTCX_vive_tracker_interaction, XR_VALVE_frame_controller_interaction).
  // Valid while the session exists.
  uint32_t extensionCount;
  const char *const *extensions;
} remixapi_XrHandlesEXT;

// A located view: position (xyz, meters), orientation (xyzw), then the field
// of view's left, right, up and down angles (radians, XrFovf).
typedef struct remixapi_XrFrameEXT {
  uint32_t structSize;    // sizeof(remixapi_XrFrameEXT)
  int64_t displayTime;    // XrTime the frame is predicted for
  uint32_t shouldRender;  // the session is visible
  float views[2][11];
  float head[7];          // position, orientation
} remixapi_XrFrameEXT;

// Whether the runtime's XR session exists (it may not be running yet).
REMIXAPI uint32_t REMIXAPI_CALL remixapi_XrIsActiveEXT(void);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_XrGetHandlesEXT(remixapi_XrHandlesEXT *handles);
// Before a host module attaches its action sets: xrAttachSessionActionSets
// works once per session, so every claim after the first recreates the
// session and its swapchains (`renewed` 1; get the handles again). Call it
// whenever the module (re)starts VR, before making objects on the session.
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_XrClaimSessionEXT(uint32_t *renewed);
// xrWaitFrame (blocks to the headset's pace), xrBeginFrame and the located
// views. Calling again before the next Present returns the same frame.
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_XrBeginFrameEXT(remixapi_XrFrameEXT *frame);
// The host's units per meter (Source: 39.37, times the module's world scale).
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_XrSetUnitsPerMeterEXT(float unitsPerMeter);
// Recentre head look on the current head pose.
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_XrRecenterEXT(void);

// The host's UI (the HUD layer: its UI draw lists and HUD raster layer) as a
// quad in the headset: the eyes show the world only, the compositor draws the
// UI over it at this pose. The desktop keeps the UI as before.
typedef struct remixapi_XrUiLayerEXT {
  uint32_t structSize; // sizeof(remixapi_XrUiLayerEXT)
  uint32_t enabled;
  uint32_t headLocked; // the pose is relative to the head (VIEW), else in the session's space
  float pose[7];       // the quad's centre: position (meters), orientation (xyzw); it faces +z
  float width;         // meters; the height follows the UI's aspect
} remixapi_XrUiLayerEXT;
// Applies from the next frame; may be called every frame.
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_XrSetUiLayerEXT(const remixapi_XrUiLayerEXT *layer);

#ifdef __cplusplus
}
#endif
