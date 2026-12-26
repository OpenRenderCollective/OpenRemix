# Caustics

Light through glass and water is bent together into bright spots and lines,
and leaves shadow where it is bent away from. The path tracer draws this in
three ways, by what the light passes and where it comes from:

| Light | Through | Method |
|---|---|---|
| sun | closed glass bodies: balls, bottles, solid props | a map per body, traced with real refraction |
| lamps | the same bodies | a ball lens in closed form, at each surface the camera sees |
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

## Settings

| Setting | `rtx.native.pathtrace.` | Default |
|---|---|---|
| Caustics | `caustics` | on |
| Strength: how bright the focused light is; 0.4 is physical | `causticsStrength` | 0.4 |
| Quality 0–2: bodies at once (4, 16, 16) and rays through them | `causticsQuality` | 1 |
| Lamps through glass | `causticsLamps` | on |
| Dispersion 0–1: colour fringes; about 0.1 is real glass | `causticsDispersion` | 0 |
| Focus depth in metres (normal-mapped surfaces) | `causticsDepth` | 0.5 |
| Contrast (normal-mapped surfaces) | `causticsContrast` | 1 |

Materials with an OpenPBR transmission dispersion spread the light by their own
amount, or by the setting's if that is more.

The debug view **Glass caustics** colours each body that takes part, and shows the
sunlight they focus on what lies behind them.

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
as coloured specks and waves behind a moving body.

The sun's shadow rays are blocked by the bodies that have a tile. The map's
light is added past the shadow denoiser, which cannot hold more than full sun.
Only its diffuse part is drawn: glossy surfaces show no sharp reflection of it.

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
