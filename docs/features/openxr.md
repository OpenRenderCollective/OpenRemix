# OpenXR stereo (experimental)

OpenRemix can render to an OpenXR headset. It doesn't path-trace two views. It path-traces one
**center view** whose projection covers both eyes, then resolves each eye from that image.

## How it works

1. **Startup** (`rtx.native.xr.enable = 1`, or `REMIX_XR=1`)
   - The runtime loads `openxr_loader.dll` by name and creates the XR instance.
   - It then creates its Vulkan instance and device through `XR_KHR_vulkan_enable2`, so the
     XR runtime picks the GPU.
   - It creates one sRGB swapchain per eye (`runtime/xr_session.cpp`).
   - Without a headset or loader, it logs why and runs as usual.
2. **Each Present**
   - `xrWaitFrame` paces the host to the headset, then `xrBeginFrame` and `xrLocateViews` run.
   - `NativeResources::applyStereoCamera` (`scene/stereo.h`) replaces the world and sky
     cameras with the center view: the host's camera (optionally with the head pose composed onto
     it), with an off-axis projection covering both eyes' fields of view plus
     `parallaxMargin`. The host's depth rows are kept.
   - The tracer, denoiser, upscaler and history run unchanged on that single view.
3. **Eye visibility** (`pathtrace/xr_eyes.cpp`, `pathtrace.comp` `XR_EYE_PASS`)
   - After the radiance cache (SHaRC) is updated, one camera ray per eye pixel is traced
     from the eye itself (no camera culling).
   - A second ray, from the center camera to that hit (view models first, as camera rays
     meet them), tells whether the center sees it.
   - Each pixel keeps its hit distance, its material factor (the cache's demodulation), its
     light in the cache (looked up at a fixed jitter within a cell) and that flag.
4. **Eye resolve** (`runtime/xr_resolve.cpp`, `upscale/shaders/xr_eye.frag`)
   - Runs after the world and view-model layers and before the HUD. The target is copied.
   - **Seen by the center:** the pixel takes the center's full-quality colour where its hit
     projects.
   - **Disocclusions** (the eye sees around a nearer surface): the pixel takes the center's
     colour per unit material factor at nearby pixels the center sees, at about the same
     distance, times its own factor. So it gets the traced view's light (denoised, steady,
     tonemapped as around it) with its own texture. Nearer neighbours weigh more. The search
     widens from 3% of the eye's width to 8% and 20% while too few are found. Unseen sky
     takes the seen sky beside it.
   - **Edges:** pixels within two of an occluder's edge, or of an unseen pixel, are filled
     too, since the center's colour there blends in the occluder.
   - **Fallbacks:**
     - With no seen neighbours, the pixel takes the cache's light, mapped to the display by a
       calibration. The calibration is the display's ratio to the cache's light, below the
       tonemapper's knee, in a pixel in 64 that both views see.
     - Without that either, or without the eye pass (no path tracer, no cache, `eyeTrace`
       0), the eye ray is marched through the center's depth along its projection (the
       epipolar line).
5. **End of frame**
   - After the submit, the eye images are released.
   - `xrEndFrame` submits one projection layer with the poses the eyes were rendered at, so the
     compositor's reprojection is correct.

**Cost:** one traced view, then per eye pixel a camera ray with a cache lookup and a visibility ray, plus two fullscreen resolves. The neighbour search and the march only run where they are needed.

**What it gets wrong:**
- View-dependent effects (mirror reflections, specular highlights) are shared by both eyes.
- Disoccluded strips borrow their light from beside them, so a shadow edge or highlight that
  falls inside one is smoothed. A faint static grain can remain there.

## Settings

| Key | Default | Meaning |
|---|---|---|
| `rtx.native.xr.enable` | 0 | Create the XR session at startup (needs a restart) |
| `rtx.native.xr.headLook` | 1 | Compose the head pose onto the host's camera (seated play in any game). Off for frames a host module drives. |
| `rtx.native.xr.unitsPerMeter` | 39.37 | Game units per tracked meter (Source: inches) |
| `rtx.native.xr.parallaxMargin` | 0.08 | Extra horizontal tangent on each side of the center view |
| `rtx.native.xr.renderScale` | 1 | Eye image size, as a fraction of the runtime's recommendation |
| `rtx.native.xr.resolution` | 1 | Center view size, as a fraction of the eyes' pixel density over the union field of view; 0: the desktop window's size |
| `rtx.native.xr.depthTolerance` | 0.03 | Relative depth match of the reprojection |
| `rtx.native.xr.mirror` | 0 | 1: the desktop shows both eyes side by side; 2: also tints filled pixels (magenta: from neighbours or the cache, cyan: march) |
| `rtx.native.xr.eyeTrace` | 1 | Trace each eye's camera rays for its disocclusions (path tracing with SHaRC); 0 marches the center's depth instead |

**XR turns off:**
- asynchronous presentation, since begin and end stay on the presenting thread;
- frame generation;
- HDR10 output.

**Center-view resolution:** the center view renders offscreen at the eyes' pixel density
over the union field of view, times `rtx.native.xr.resolution` (square pixels, independent of
the window), capped by the GPU's memory (about 1.3 KB per pixel with path tracing,
ray reconstruction, the sky and volumetrics; past it the device is lost). The desktop window
shows it fitted, letterboxed. The upscaler's preset still sets
the traced resolution within it. With `resolution` 0, or where the window's swapchain cannot
take blits, the center view renders at the window's size instead (stretched to the union).
The developer UI is drawn into the center view at window scale, so in XR it appears smaller in
the mirror.

## Host modules (`remix_xr_ext.h`)

A module that drives the head (input, hands, the game's camera) borrows the runtime's session
instead of creating its own:

- **`remixapi_XrGetHandlesEXT`:** the instance, session, system, space, the instance's
  `xrGetInstanceProcAddr` and its enabled extensions. Where the runtime offers them, these
  include hand tracking, eye gaze, Vive trackers, Valve frame controllers and the clock
  conversion.
- **`remixapi_XrClaimSessionEXT`:** called whenever the module starts VR, before it makes
  anything on the session. Action sets attach once per session, so every claim after the
  first recreates the session and its swapchains (`renewed` = 1: get the handles again).
- **`remixapi_XrBeginFrameEXT`:** once per game frame, before the view is set up. It returns the
  predicted display time and the located views. The module places the game's camera at the head;
  the runtime ends the frame at the next Present.
- **`remixapi_XrSetUnitsPerMeterEXT`:** the module's world scale.

The game must render single-threaded, so that a frame's begin and its Present stay paired.

GMXR's `openremix` branch (gmcl_vrmod) does this: it attaches its action sets to the shared
session, and in OpenRemix mode its Lua renders one view at the head to the back buffer.
