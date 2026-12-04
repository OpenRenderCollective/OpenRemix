# Lighting below the geometry's resolution

`rtx.native.pathtrace.lightingScale` (1 to 4, default 1: off) traces and
denoises the frame at 1/scale of the render resolution on each axis while the
geometry (edges, textures, depth, motion) stays at the render resolution. A
prototype: opaque surfaces only get their own albedo back.

It needs raster primary visibility and an upscaler other than DLSS Ray
Reconstruction; FSR's native AA preset counts (render resolution = output).

## How it runs

- `PathTracer::Gpu::createTarget` gives the upscaler the render size it asked
  for (`geometryExtent`) and the tracer `extent` = that / scale. Everything the
  tracer does (its own G-buffer, every pass, NRD, the composed frame) is at
  `extent`, unchanged.
- `recordPrimary` rasterizes the G-buffer a second time at `geometryExtent`
  ("Geometry G-buffer"), with the upscaler's jitter for that size
  (`geometryJitter`) and its own texture footprint (`PrimaryPush::geometry`).
- `upscale::Renderer::record` first runs `lighting_upsample.comp`
  ("Lighting upsample"): each geometry pixel takes the composed pixels around
  it that are of its surface (same kind, on its plane, facing its way; the four
  around it, else the sixteen around those, else the nearest as it is), each
  times this pixel's albedo over its own (opaque surfaces; `+ 0.04` on both
  keeps dark texels and what is not diffuse light from being scaled far). It
  writes the colour, the transmission, and depth and motion from the
  full-resolution positions. The upscaler then sees a frame of the geometry's
  size.
- The lighting's jitter is the geometry's, scaled: a geometry pixel keeps its
  place among the lit pixels around it, so its weights, albedo ratios and edge
  fallbacks do not change from frame to frame.
- `lightingScaleFrames` (0 to 32, default 8): an opaque pixel's upsampled
  light (the colour over the lit pixels' albedo) is averaged with what the
  pass kept of it from the last frames, found by the geometry's motion and
  taken only from pixels that were at its depth then. It is this that steadies
  the few lit pixels' flicker; the upscaler's own history clamps to the
  current frame and lets it through. 0 or 1: this frame's light alone.
- `lightingScaleDebug`: 1 paints pixels that found no lit pixel of their
  surface magenta, 2 leaves the albedo as it was lit, 3 gives the lighting the
  upscaler's jitter for its own size (as it first was), 4 shows this pass's
  motion against the tracer's own (green within a quarter of a pixel).

## Measurements

Quadro T1000, software ray queries, BetaRT (fixed view at noon, 854x480
output, FSR 3.1), GPU pass timers, medians of 30 frames:

| | GPU frame | of which |
|---|---|---|
| ultra performance (284x160), scale 1 | 11.5 ms | |
| native AA, scale 3 (lit at 285x160) | 15.6 ms | geometry G-buffer 3.0, upsample 0.4, FSR 1.1 (0.6 at ultra performance) |
| native AA, scale 2 (lit at 427x240) | 22.8 ms | |
| native AA, scale 1 | 57.7 ms | |

At scale 3 block edges and textures are the native frame's; sun shadow edges
are a little softer and slightly speckled by the albedo exchange.

## Stability

Deviation of each pixel's luma over 12 screenshots of the still view (mean
over the image, of 0..1), same scene:

| | native AA geometry | ultra performance geometry |
|---|---|---|
| scale 1 | 0.0011 | 0.0021 |
| scale 2 | 0.0017 | 0.0035 |
| scale 3 | 0.0021 (0.0025 with a jitter of its own) | 0.0049 (0.0061) |

Those are without the light's history (`lightingScaleFrames = 0`). With it,
native AA at scale 3: 0.0025 without, 0.0013 over 8 frames, 0.0010 over 16
(scale 1: 0.0011). Panning, frames with it are no less alike than without. It
takes the upsample from 0.40 to 0.56 ms.

The scale divides the upscaler preset's resolution, so on ultra performance
scale 3 lights 95x53 pixels: the denoised indirect light of whole faces wavers
(the deviation is in the shade, not in the sun or the textures). At native AA,
scale 3 is as steady as ultra performance alone, which has the same lighting.
With the camera panning (the same turn every frame, 3 px a frame), the motion
written here is within a quarter of a pixel of the tracer's own everywhere but
the held item's outline, and at native AA frames the same number of presents
apart are as alike at scale 3 as at scale 1: the image's shift between them
varies by 0.02 px either way, and what differs once it is taken out is the same
(0.0195 and 0.0194 of luma, three presents apart).

## Not done

- Motion of moving objects has not been checked (the camera's has). Their
  lighting is as noisy as at the lighting's resolution, and now sharp.
- Sheets (water, glass), the sky and emissive or fogged pixels are upsampled
  without separating their light from the surface's albedo.
- The tracer's own G-buffer is still rasterized (1.5 ms); it could be picked
  from the geometry's. The stable depth pass (0.7 ms) repeats the geometry
  pass's depth when the render size is the output's.
- The geometry pass is recorded on one thread.
- The Metal backend has its own primary push constants and does not set
  `Draw::geometry`.
- No control in the developer panel.
