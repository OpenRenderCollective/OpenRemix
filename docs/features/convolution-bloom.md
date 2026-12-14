# Convolution bloom

`rtx.native.pathtrace.convolutionBloom` (default off) adds glare: the
diffraction pattern of a camera aperture (a starburst with one ray pair per
blade, rings, spectral fringes), convolved over the whole linear HDR frame by
FFT. It is independent of the pyramid bloom (`bloom`): either, both or
neither can be on. Path tracing backend, Vulkan only.

| Key (`rtx.native.pathtrace.`) | Range | Default | |
|---|---|---|---|
| `convolutionBloom` | 0, 1 | 0 | The pass. |
| `convolutionBlend` | 0 to 1 | 0.1 | The fraction of each pixel's spreading light that moves into the glare. |
| `convolutionThreshold` | 0 to 10000 | 0 | Luminance (scene-linear, before exposure) below which nothing spreads. 0: all light spreads, as through a real lens. |
| `convolutionKnee` | 0 to 1 | 0.5 | The soft transition around the threshold, a fraction of it. |
| `convolutionLimit` | 0 to 10^6 | 0 | Each pixel's spreading light is capped at this luminance (0: no cap), so a single firefly does not flash as a whole starburst. |
| `convolutionSize` | 0.05 to 16 | 1 | The pattern's scale: at 1 its core is about 1% of the frame's width. |
| `convolutionContrast` | 0.05 to 4 | 1 | The exponent on the pattern's falloff from its peak: below 1, brighter rays and rings. |
| `convolutionQuality` | 0-2 | 0 | The FFT grid: 512, 1024 or 2048 texels square. |
| `convolutionBlades` | 0 to 32 | 6 | Aperture blades; below 3 the aperture is a circle. |
| `convolutionRoundness` | 0 to 1 | 0.1 | The blades' bow toward the circle. |
| `convolutionRotation` | -360 to 360 | 15 | The aperture's rotation, degrees. |
| `convolutionVanes` | 0 to 16 | 0 | Opaque vanes from the centre outward (a telescope's spider). |
| `convolutionVaneWidth` | 0 to 1 | 0.02 | Their width, a fraction of the aperture's diameter. |
| `convolutionDust` | 0 to 1 | 0 | Opaque specks over the aperture (a faint, irregular halo). |
| `convolutionSeed` | integer | 1 | The specks' placement. |
| `convolutionDispersion` | 0 to 8 | 1 | Each wavelength's pattern scaled by (wavelength / 550 nm)^dispersion: 1 physical, 0 white. |
| `convolutionSteps` | 1 to 256 | 32 | Wavelengths summed between 380 and 780 nm. |
| `convolutionKernelPath` | path | empty | A PNG, JPEG, TGA, BMP or Radiance HDR image (at most 4096 pixels square, relative to the game's working directory). Empty: the procedural aperture. |
| `convolutionSkyMask` | 0, 1 | 0 | The NUMOS sky neither spreads nor loses light, apart from its sun's disc. |
| `convolutionKernelIsAperture` | 0, 1 | 1 | The image is the aperture's transmission (its brightness, linear), diffracted and dispersed; 0: the image is the finished kernel (sRGB-encoded if 8-bit), centred and scaled by `convolutionSize`. |

The developer panel has them on the Post-Process tab, under "Convolution
bloom".

## Energy

The kernel is normalized so that each channel sums to 1. The composite takes
`blend` of each pixel's spreading light (threshold, knee and limit applied,
`postfx/shaders/glare.glsl`) away from the pixel and adds the convolution
back, so light is moved, not added: a flat frame stays as bright, and with no
threshold the result is `mix(colour, convolved, blend)`, as the pyramid bloom
mixes. Most of an aperture's light stays in the pattern's core; the rays and
rings carry a small part, so they show around the brightest sources, as in a
photograph. `convolutionContrast` below 1 moves more into them.

## Sky mask

With `convolutionSkyMask`, a pass at the frame's size marks the sky: pixels
whose camera ray missed (the denoiser's opaque depth from 1e9, the NUMOS
composite's own test) and whose view direction lies outside the sun's disc
(its angular diameter, with a margin for its soft edge and the upscaler's
spread). Marked pixels add nothing to the glare, and the composite leaves
them their light. The path tracer supplies it (`postfx::SkyMask`) only while
NUMOS draws the sky: the sky enabled, the denoiser on (the NUMOS composite
needs it) and the game's sky not over it. The sun is NUMOS's brightest light,
which at night is the moon.

## How it runs

`postfx::Renderer::record` records `postfx::Convolution`
(`postfx/convolution.cpp`, `postfx/shaders/convolution.comp`) after the
pyramid bloom, from the same frame (the upscaler's output, or the traced
image), and `composite.glsl`'s `postColor` applies it after the pyramid's mix,
before exposure, contrast and tone mapping.

The frame is averaged onto the n x n grid at its origin, half the grid's
width (the larger axis), with black past it, so a kernel reaching half the
grid spreads light across the whole frame without wrapping onto its far side;
the kernel is windowed to that reach. The glare's shape is the same fraction
of the frame at every grid size; a finer grid draws it sharper. At 2560 x
1440 a texel of the 512 grid spans 10 pixels, of the 1024 grid 5, of the 2048
grid 2.5. A grid texel per pixel is not offered: with that padding it needs
an 8192 grid at 1440p, about 16 times the 2048 grid's work. The composite
reads the result with a Catmull-Rom bicubic filter (five bilinear taps), so
its texels do not show.

Every channel is a real signal, so its spectrum is Hermitian, and only the
columns 0 to n/2 of each row's transform are kept. Two real channels share
each complex value in the row transforms (red + i green, blue + i 0),
separated by their conjugate symmetry.

The kernel is made again only when one of its settings changes:

1. The aperture's transmission, 4 x 4 supersampled, its diameter a quarter of
   the grid; its 2D FFT; the squared magnitude, centred, is the Fraunhofer
   diffraction pattern.
2. For each wavelength the pattern is resampled at a scale proportional to the
   wavelength (`dispersion`) with its energy kept, weighted by the CIE 1931
   colour matching functions (the analytic fit of Wyman, Sloan and Shirley
   2013) and converted to linear BT.709.
3. The kernel's FFT; each channel's spectrum is divided by its value at the
   origin (the channel's sum). An aperture's pattern is point-symmetric, so
   its spectrum is real and only real parts are kept; a kernel image keeps
   complex values.

Each frame (when the frame or the source settings changed):

1. Prefilter: the frame's spreading light averaged onto the grid's texels in
   the frame's region.
2. Rows: the forward transform of only the frame's rows (and a 2-row margin).
3. Columns: each column's forward transform (rows past the frame's are zero),
   times the kernel's spectrum, and its inverse, kept only for the frame's
   rows; a workgroup per column pair, one line at a time.
4. Rows inverse: the frame's rows back to light, into the result (the
   frame's region and a 2-texel margin, (n/2 + 2) square).

The transforms are mixed-radix Stockham in shared memory (radix 8, and one
radix-2 or radix-4 stage), natural order in and out, a line per workgroup of
n/8 threads: 16 KiB of shared memory at n = 1024, 32 KiB at 2048. A device
with less than 32 KiB falls back from 2048 to 1024 and says so in the panel.

GPU time on an RTX 5070, on top of the pyramid bloom, with the kernel cached:

| Display | 512 | 1024 | 2048 |
| --- | --- | --- | --- |
| 1920 x 1080 | 0.08 ms | 0.14 ms | 0.41 ms |
| 2560 x 1440 | 0.13 ms | 0.25 ms | 0.47 ms |
| 3840 x 2160 | 0.55 ms | 0.63 ms | 0.59 ms |

At 4K most of it is the prefilter's read of the frame. Memory, allocated only
once the pass first runs: about 9 MiB at 512, 34 MiB at 1024 and 136 MiB at
2048. `REMIX_POSTFX_PROFILE` and the GPU timers list "Convolution bloom" (each
frame) and "Convolution bloom kernel" (on a settings change).

## Not covered

- Metal: the composite's layout is mirrored, the pass is not (its blend is
  always 0 there).
- Forward+ and the raster fallback: their options have no convolution bloom.

This is an independent implementation of well-known optics (Fraunhofer
diffraction, the convolution theorem); no code from other convolution bloom
tools is used.
