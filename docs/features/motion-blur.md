# Motion blur

`rtx.native.pathtrace.motionBlur` (default off) draws what moves across the
screen out along its motion since the previous frame, as over a camera's
exposure. Path tracing backend with the temporal denoiser (its motion
vectors); Vulkan only.

| Key (`rtx.native.pathtrace.`) | Range | Default | |
|---|---|---|---|
| `motionBlur` | 0, 1 | 0 | The pass. |
| `motionBlurShutter` | 0 to 1 | 0.5 | The exposure as a fraction of the frame's interval: 0.5 is a 180 degree shutter, 1 joins each frame's blur to the next. |
| `motionBlurSamples` | 3 to 64 | 12 | Taps to each side of a pixel at most (one per two pixels of blur, three at least). |
| `motionBlurViewModelOnly` | 0, 1 | 0 | Only view models blur. |

The developer panel has them on the Post-Process tab, under "Motion blur".

## View models only

A view model's motion vectors are its motion on screen: a weapon the camera
carries does not move when the camera turns, and does when it sways, recoils
or is reloaded. With `motionBlurViewModelOnly` every other pixel counts as
still, so the world stays sharp however fast the camera turns and the weapon
alone blurs, over the world behind it. The mask is the path tracer's: a pixel
whose camera ray met a view model first (`pathtrace.comp` writes it to the
alpha of the denoiser's `PbrSpecularFactor` image). View models drawn as raster
overlays after the composite (not traced) are not blurred at all.

## How it runs

`PathTracer::prepare` records `postfx::MotionBlur` (`postfx/motion_blur.cpp`,
`postfx/shaders/motion_blur.comp`) on the finished linear HDR frame: the
upscaler's output at display resolution, or the tracer's own image without an
upscaler. The result is copied back into that image, so the exposure meter,
bloom and the display composite read the blurred frame; nothing else changes.
A frame that is shown again without being traced is not blurred twice, and
diagnostic views are not blurred.

The filter is the single-frame reconstruction filter of vort_Shaders (MIT;
`ThirdPartyLicenses.txt`), after McGuire et al. 2012, Guertin et al. 2014 and
Jimenez 2014, on the frame's real motion vectors:

1. Vectors (guide resolution): each pixel's half blur vector in display
   pixels, `motion x shutter / 2`, at most two tiles long and none under a
   pixel of motion, with the view depth; both of the nearest surface in the
   pixel's 3x3, so a moving edge keeps its blur where the upscaled colour
   spreads over neighbouring guide pixels.
2. Tiles (display height / 27 pixels: 40 at 1080p): the longest vector in each.
3. Neighbourhoods: the longest of the 5x5 tiles around each; a tile off the
   axes counts only where its vector points along the line to the centre.
4. Gather (display resolution): taps to both sides, alternately along the
   neighbourhood's vector and the pixel's own, jittered by interleaved gradient
   noise. Each tap counts as background (it lies behind and the pixel's own
   blur reaches it) or foreground (it lies in front and its blur reaches the
   pixel), by a soft depth step, the two blur lengths and how far each moves
   along the line of taps. What the taps leave uncovered is filled with the
   background's mean, which keeps a still foreground from haloing and brings
   the background back behind a moving edge.

The blur is of linear light before exposure and tonemapping, so highlights
streak as they would on film. It runs after the upscaler: the upscaler and the
denoiser see the sharp frame, and the taps' noise is not averaged over frames
(raise `motionBlurSamples` if long blurs look grainy).

## Limits

- What has no motion vector does not blur along its own motion: particles,
  sprites, halos and raster overlays are drawn after the composite, and
  blended surfaces without an opaque surface behind them have none.
- The guides are at render resolution; under a strong upscale the edge of a
  blur follows their pixels.
- A blur is at most two tiles long to each side (about 7% of the display's
  height).
