# Sparse rendering

`rtx.native.pathtrace.sparseRendering` (0/1, default 0; the Rendering tab's
**Sparse rendering** checkbox, shown with DLSS Ray Reconstruction) traces bounce
light for only part of the pixels each frame and leaves the rest to Ray
Reconstruction. It
follows dxvk-remix's `rtx.sparseRendering`, including its rate scaling.

## What is rendered

- A blue-noise threshold selects the frame's pixels: evenly spread over the
  screen, and per pixel evenly over 32 frames. The pattern moves every 32
  frames: in one such cycle a pixel is lit slightly more or less often than the
  rate (1.8% at a rate of 0.57, 7% at 0.15), which would otherwise stay at the
  same pixels.
- Selected pixels get an indirect path, at 1 / rate times its radiance. The
  others get none. Sun, local and emissive lights at the first surface are
  computed at every pixel: with the split primary they cost less for the whole
  screen (0.7 ms at 1280x720, RTX 5080) than for a scattered 57% of it (1.4 ms).
- Guides (albedo, normal, roughness, depth, motion), emission, sky and
  transparent layers are computed at every pixel, as without sparse rendering.

The path tracer's other passes are unchanged. Sparse rendering needs DLSS Ray
Reconstruction and stays off with ReSTIR, a separate local-lighting pass,
local-light reuse, accumulation and debug views. The timings dump says
which (`# sparse rendering: ...`), as does the Rendering tab.

That needs the wavefront kernels (`rtx.native.pathtrace.wavefrontIndirect`,
Vulkan; see [GPU optimizations](gpu-optimizations.md)); while they compile the
frame is dense. Without them (and on Metal) the paths are traced inline in the
lighting pass, and the selected pixels get that whole pass, direct light
included, at 1 / rate times its radiance.

## Sampling rate

The rate is the share of the pixels lit each frame.

| Setting (`rtx.native.pathtrace.`) | Default | |
|---|---|---|
| `sparseAdaptiveRate` | 1 | Scale the rate with the render resolution. 0: `sparseSamplingRate` as is. |
| `sparseSamplingRate` | 0.1 | The rate at 2227x1238 (4K output, DLSS Auto). |
| `sparseResolutionExponent` | 0.91 | rate = `sparseSamplingRate` x (2227x1238 / render pixels) ^ exponent. 0: the same rate everywhere; 1: the same number of lit pixels. |
| `sparseQuality` | 0.3 | Moves the scaled rate, in log space, towards 1/16 (0) or 1 (1); 0.5 leaves it. |
| `sparseMaxRate` | 0.75 | Above this rate sparse rendering is off. |

A lower render resolution leaves Ray Reconstruction less to rebuild from, so
it takes a higher rate. dxvk-remix's graphics presets pair the rate and
exponent (its quality is 0.5):

| Preset | Rate / exponent | Share lit at 1280x720 | at 1920x1080 |
|---|---|---|---|
| Ultra | 0.357 / 0.69 | 76% (over `sparseMaxRate`: off) | 43% |
| High | 0.228 / 0.83 | 57% | 29% |
| Medium | 0.125 / 0.83 | 31% | 16% |
| Low | 0.1 / 0.91 | 27% | 13% |

The defaults are Low at quality 0.3, which lights fewer still: 15% at
1280x720, 10% at 1920x1080, and never enough to pass `sparseMaxRate`. They are
a tuned Garry's Mod profile's, not dxvk-remix's.

## How it runs

`pathtrace/sparse.cpp`, `sparseSelected` and the two passes in `pathtrace.comp`.

1. **Select and list** (`sparseCompact`): one group per 16x16 tile marks its
   selected pixels, claims a run in the pixel list and writes them in Z order.
   A second one-invocation pass (`sparseArgs`) publishes the count as an
   indirect dispatch.
2. **Paths of selected pixels** (`wavefrontIndirect`): the wavefront start and
   finish kernels, dispatched indirectly over the list (`indirectListLaunch`).
   The kernels between them take their paths from queues, so they shrink with
   it. A path's records are kept by its place in the list
   (`wavefrontPathPixel`), so a group writes whole runs of memory; by pixel,
   with every second pixel missing, the start kernel took twice the time of the
   dense one. The finish kernel scales the light, and the results of the other
   pixels are cleared to zero before the round. The paths of transparent
   sheets, a round of their own, stay dense.
3. The opaque pass is the dense one, split primary included: no variants of its
   own to compile.

Without the wavefront kernels, in place of 2 and 3, the opaque shader runs
twice, in two variants that compile on first use (the frame is dense until
then) and without the split primary:

- **Guides of unlit pixels** (`sparseLaunch` 2), over the screen; selected
  pixels return at once.
- **Lighting of selected pixels** (`sparseLaunch` 1), indirectly over the list.
