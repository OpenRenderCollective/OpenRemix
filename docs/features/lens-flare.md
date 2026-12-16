# Lens flares

`rtx.native.pathtrace.lensFlare` (default off) adds the ghosts that bright
lights leave in a photograph: light that one of the lens's surfaces reflects
back and another reflects forward again, landing on the sensor as a chain of
coloured discs in the iris's shape. They are traced through the surfaces of a
real lens. Path tracing backend, Vulkan only.

The other half of a flare, the starburst around the light itself, is the
[convolution bloom's](convolution-bloom.md). The two are independent and stack.

| Key (`rtx.native.pathtrace.`) | Range | Default | |
|---|---|---|---|
| `lensFlare` | 0, 1 | 0 | The pass. |
| `lensFlareIntensity` | 0 to 1000 | 1 | 1: what the lens really reflects. |
| `lensFlareThreshold` | 0 to 10000 | 4 | Luminance, after exposure, above which a pixel belongs to a light. |
| `lensFlareLimit` | 0 to 10^6 | 0 | Each pixel's light is capped at this luminance, before exposure (0: no cap), against fireflies. |
| `lensFlareLens` | 0-2 | 0 | 0: double Gauss 50 mm f/2, 1: wide angle 22 mm, 2: telephoto 250 mm f/5.6. |
| `lensFlareLensPath` | path | empty | A prescription file in its place (below), relative to the game's working directory. |
| `lensFlareCoating` | 0 to 1 | 1 | The surfaces' anti-reflection coating; 0: bare glass, for much brighter, colourless ghosts. |
| `lensFlareCoatingWavelength` | 380 to 780 | 550 | The wavelength it lets through best, nm. |
| `lensFlareCoatingVariation` | 0 to 0.5 | 0.15 | How much that differs from surface to surface, a fraction of it. |
| `lensFlareDispersion` | 0 to 8 | 1 | 1: the glasses' own, 0: none. |
| `lensFlareStop` | 0.5 to 64 | 4 | The f-number; never wider than the lens opens. |
| `lensFlareBlades` | 0 to 32 | 6 | Iris blades; below 3 it is a circle. |
| `lensFlareRoundness` | 0 to 1 | 0.1 | The blades' bow toward the circle. |
| `lensFlareRotation` | -360 to 360 | 15 | The iris's rotation, degrees. |
| `lensFlareLights` | 1 to 8 | 4 | The most lights that flare at once: the brightest. |
| `lensFlareGhosts` | 1 to 128 | 48 | The most ghosts of each: the lens's brightest. |

The developer panel has them on the Post-Process tab, under "Lens flares".

## How bright

At intensity 1 a flare is as bright, against its light, as the lens makes it:
all of the double Gauss's ghosts together hold about 0.05% of the light's flux.
That shows for the sun and for little else. Without coatings it is tens of times
more. Raise the intensity for lamps, or lower the coating.

## Lenses

The built-in lenses are designs from W. J. Smith's *Modern Lens Design*, in the
scaled form of the pbrt renderer's lens files. Those list refractive indices
only, so the Abbe numbers are the nearest catalogue glasses'. The tests check
each lens's computed focal length against the published one.

A prescription file has a line per surface, from the front, in millimetres: its
radius (positive: centred behind it, 0: flat), the distance to the next surface,
the index and Abbe number of the medium behind it (air: `1 0`), and its clear
diameter. The aperture stop is a line of its own, in air:

```
name Singlet   # optional
50   5 1.5168 64.17 20
-50  2 1      0     20
stop 0 10
```

The last distance is not used: the sensor is at the lens's focus. A file that
cannot be used is reported in the panel, and the double Gauss takes its place.

The frame is taken for a 36 mm wide sensor, and a light stands where its image
falls on it, whatever the game's field of view. The view's field and the lens's
need not agree.

## How it runs

`postfx::Renderer::record` records `postfx::LensFlare` (`postfx/lens_flare.cpp`,
`postfx/shaders/lens_flare.*`) after the convolution bloom, from the same frame,
and `composite.glsl`'s `postColor` adds its image before exposure. The optics
are in `postfx/lens.cpp`, which needs no GPU.

When a lens setting changes, on a thread of its own (tens of milliseconds; the
last lens is used meanwhile):

1. The media's indices at each wavelength (Cauchy's equation through index and
   Abbe number), and the sensor's place at the paraxial focus.
2. Every pair of surfaces is a ghost. Rays traced through each rank them by the
   light they bring to the sensor.
3. For the brightest, the part of the front of the lens that their light comes
   in by, for 16 angles of the light. A lens is round, so the angle is all that
   matters.

Each frame:

1. Tiles: the light above the threshold, summed over at most 128 x 128 tiles.
2. Peaks: a tile brighter than those around it is a light. Its flux and centroid
   are taken over a smooth window that follows it, so ghosts glide.
3. Select: the brightest lights are matched to the last frame's. New ones
   brighten over 20 ms, lost ones fade over 100 ms, and a camera cut skips both.
4. Trace: 32 x 32 rays for each light, ghost and one of five wavelengths, with
   refraction at every surface and the coated Fresnel reflectance at the two that
   reflect. What the others let through is taken at normal incidence.
5. Density: the area each cell of rays covers going in, over the area it covers
   on the sensor: the light's concentration, which draws the caustics.
6. Sort: ghosts too faint to show are dropped, and the large ones set apart. Each
   gap between two wavelengths is cut into slices about a pixel apart (at most
   16), so that colours run into each other.
7. Draw: the grids at the display's resolution, each slice's rays interpolated
   between the traced wavelengths, added up where they land and cut by the
   iris's blades and the surfaces' rims. Ghosts wider than about a quarter of
   the frame are soft and cover much of it: they go to an image about 640 pixels
   wide, in two slices a gap, and are smoothed over the rest's. Cells smaller
   than three texels are widened to that, keeping their light, so that ghosts in
   focus do not flicker.

What a game rasterizes (skies, effects, the view model) is drawn onto the tone
mapped image, after the composite, and would cover the flares. In a frame with
such draws the composite leaves the flares out, and `postfx::LensFlareOver`
(`postfx/lens_flare_over.cpp`) adds them after those draws, under the HUD: each
pixel goes back through the tone curve and the contrast, takes the flare's light
and goes forward again, which gives what the composite would have. With frame
generation, particles are still drawn after them.

Lights come from the image, so whatever hides one hides its flare, and a light
off the screen has none.

GPU time on an RTX 5070, every ghost bright enough to be drawn (the worst case;
for dimmer lights most are dropped):

| Display | 1 light | 4 lights |
| --- | --- | --- |
| 1920 x 1080 | 1.98 ms | 4.04 ms |
| 2560 x 1440 | 2.35 ms | 4.81 ms |
| 3840 x 2160 | 3.77 ms | 7.27 ms |

Fewer `lensFlareGhosts` or `lensFlareLights` cost less.

Memory, allocated once the pass first runs: about 33 MiB for the rays and tables
at the default settings, and an image of the display's size (8 bytes a pixel);
a copy of the frame too once flares are drawn over raster. The GPU timers list
"Lens flare lights", "Lens flare rays", "Lens flare ghosts" and "Lens flare over
raster".

## Not covered

- Metal: the composite's layout is mirrored, the pass is not (its intensity is
  always 0 there).
- Forward+ and the raster fallback: their options have no lens flares.
- Lights are points: a wide one's ghosts are not blurred by its size, and one
  wider than about 7% of the frame counts as several.
- Rasterized lights: the lights are found in the traced image.
- Lights off the screen, dirt on the lens, and anamorphic lenses.

The method is that of M. Hullin, E. Eisemann, H.-P. Seidel and S. Lee,
"Physically-Based Real-Time Lens Flare Rendering" (ACM Transactions on Graphics
30(4), 2011). The idea of bringing it here came from
[realflare](https://github.com/beatreichenbach/realflare), an offline lens flare
renderer. This is an independent implementation: no code from realflare, which
is under the GPL, or from other lens flare tools is used.
