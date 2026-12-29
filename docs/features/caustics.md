# Caustics

Light through glass and water is bent together into bright spots and lines,
and leaves shadow where it is bent away from. Smooth metal throws light onto
what is around it. The path tracer draws this in four ways, by what the light
meets and where it comes from:

| Light | Through or off | Method |
|---|---|---|
| sun | closed glass bodies: balls, bottles, solid props | a map per body, traced with real refraction |
| sun | smooth metal objects | a map per body of all directions around it, traced with real reflection |
| lamps | the same glass bodies | a ball lens in closed form, at each surface the camera sees |
| any | water and glass with a normal map | the light's focusing estimated from the map's slopes, on the shadow ray |

Flat panes without a normal map only tint and dim the light. The raster and
Metal backends, and devices without ray queries, have the last method alone.

## Which glass takes part

A body needs no normal map. It qualifies when its material is translucent, its
mesh is nearly closed (up to 2% open edges) and it is no flat pane (its
thinnest side at least a tenth of its longest). Skinned meshes, decals, view
models, ray portals and bodies past 4 m in radius or 60 m from the camera are
left out. A thin-walled material on a closed mesh counts as solid. Of those
that qualify, the ones that look largest are taken, up to the quality's number.

A material's caustics can be turned off, or on, with **Override caustics** in the
material editor (`openremix:caustics` in USD).

Metal takes part when it is no larger or farther than that, smoother than a
roughness of about 0.5, and not skinned, a decal or a view model. It need not be
closed. Where a map gives the metalness or roughness, each ray reads it: metal with
paint on it reflects where it is bare. The sun alone is reflected, not lamps,
and glass's own faint reflection is left out.

## Settings

| Setting | `rtx.native.pathtrace.` | Default |
|---|---|---|
| Caustics | `caustics` | on |
| Strength: how bright the focused light is; 0.4 is physical | `causticsStrength` | 0.4 |
| Quality 0–2: bodies at once (4, 16, 16) and rays through them | `causticsQuality` | 1 |
| Lamps through glass | `causticsLamps` | on |
| Dispersion 0–1: colour fringes; about 0.1 is real glass | `causticsDispersion` | 0 |
| Reflected sunlight: off metal objects | `causticsMirrors` | on |
| Focus depth in metres (normal-mapped surfaces) | `causticsDepth` | 0.5 |
| Contrast (normal-mapped surfaces) | `causticsContrast` | 1 |

Materials with an OpenPBR transmission dispersion spread the light by their own
amount, or by the setting's if that is more.

The debug view **Object caustics** colours each body that takes part, and shows the
sunlight they throw on what is around them.

## The sun

Each body has a tile across the sun's direction, twice its radius to each side
(192 x 192 texels). A frame traces a grid of rays through up to four tiles: each
ray refracts at every surface it meets by Snell's law, loses what Fresnel
reflection and the glass's colour take, and is splatted where it lands. Where
light lands is kept with its depth, so it does not leak through what it falls
on. A tile averages 64 updates, then one settled tile is refreshed a frame in
turn. While a body moves its tile keeps four, and traces up to sixteen times
the rays: with few, their grid shows as waves.

Where the glass disperses, each ray parts into red, green and blue as it enters,
and each is followed on its own. One colour a ray would cost a third, but shows
as coloured specks and waves behind a moving body. A colour is no single
wavelength: each ray takes one from the band the colour responds to (the CIE 1931
observer in sRGB), spread evenly over neighbouring rays and frames, so the light
adds up to a continuous spectrum: yellow and cyan between the three, and violet
past blue. Camera rays and paths through dispersive glass take theirs the same way.

The sun's shadow rays are blocked by the bodies that have a tile. The map's
light is added past the shadow denoiser, which cannot hold more than full sun.
Only its diffuse part is drawn: glossy surfaces show no sharp reflection of it.

## All directions

What metal reflects may land anywhere, so its map is not across the sun: it holds
every direction from the body's centre, on an unfolded octahedron (512 x 512
texels), with the distance the light lands at. The light on a surface follows
from the light in its direction over the distance squared. Rays reflect up to ten
times off the same body, so a hollow one focuses. A roughness spreads them by the
GGX lobe. Up to 2, 4 or 8 bodies have such a map, by the quality.

A glass body that is not round has one too, for the light it bends past its tile
across the sun: a prism's spectrum lands well beside what is behind it.

A bounce ray that meets the metal would find the same reflection by chance, as
fireflies: after a diffuse bounce the map's light takes its place.

A texel is about a third of a degree, a few centimetres at five metres: sharper
patterns blur.

## Lamps

For a ball, where each ray from a lamp lands is known exactly, so the light at a
point follows from its place behind the ball, without tracing. Other shapes are
shadowed by their real outline, and their light goes from evenly dimmed (a
box) to the ball's (a nearly round body). The brightest core is held at 16
times the bare lamp's light. Bounced light takes lamps as if the bodies were not
there.

## Code

`src/native/scene/caustic_body.cpp` (which meshes), `src/native/pathtrace/caustics_policy.h`
(which bodies, how many rays), `caustics.cpp`, and the shaders `caustics.glsl` and
`caustic_trace.glsl`. Tests: `tests/pathtrace/caustics.cpp` and `caustics_policy.cpp`.
