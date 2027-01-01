# Caustics

Light through glass and water is bent together into bright spots and lines, and
leaves shadow where it is bent away from. Smooth metal, and faintly glass, throws
light onto what is around it. A path from the camera all but never finds the small
sun through glass, so the path tracer also traces paths the other way: from the
sun and from lamps, through and off these bodies, onto the pixels where they land.

Every frame stands alone. Nothing is accumulated or stored in maps, so the light
has the picture's own resolution and moves with whatever moves it in the same
frame. Its noise is Ray Reconstruction's or the denoiser's to remove, as any
other light's.

It needs hardware ray queries; the raster and Metal backends have no caustics.
Glowing surfaces (emissive triangles) are not traced so, only the sun and sphere
lights: lamps, spot lights, flashlights.

## What takes part

By material and shape alone. There is no limit that would leave one object out
for another: more of them mean fewer rays for each.

| Body | Light through it | Light off it |
|---|---|---|
| solid glass: its mesh has an inside (balls, blocks, domes and tubes whose wall has two sides) | refracted | yes |
| water: a surface of a translucent material with a body (no thin wall) | refracted | yes |
| a single sheet of glass, curved (one layer, or one drawn from both sides) | dimmed, most by its outline | yes, also from its inside |
| a flat pane | as any glass surface | yes |
| smooth metal | | yes |

Glass is a translucent material, or an ordinary alpha-blended PBR surface with a
roughness up to 0.35: many games draw glass so. Metal is up to a
roughness of about 0.5; where a map gives metalness or roughness each ray reads
it. A mesh that is not quite closed has an inside if most lines across it go in
as often as out, so a wall whose rim another part covers is solid
(`scene/caustic_body.cpp`).

Skinned meshes, decals, view models and ray portals are left out. **Override
caustics** in the material editor (`openremix:caustics` in USD) turns a
material's off.

## Settings

| Setting | `rtx.native.pathtrace.` | Default |
|---|---|---|
| Caustics | `caustics` | on |
| Brightness; 1 is physical | `causticsBrightness` | 1 |
| Quality 0-2: 131, 262 or 524 thousand rays a frame | `causticsQuality` | 1 |
| Dispersion 0-1: colour fringes; about 0.1 is real glass | `causticsDispersion` | 0 |
| Reflected light | `causticsMirrors` | on |
| Lamps and flashlights | `causticsLocalLights` | on |

Near the camera the rays meet the simulated waves (water-waves.md) where they
enter the water: splashes, wakes and surf throw caustics, foam shades what is
below it. Smoke and fire (Flow) dim the sun's rays that reach a body.

The debug view **Object caustics** colours each body that takes part, and shows
the light they throw on what is around them.

## How it works

1. **Rays** (`caustics_policy.h` causticCasters, `caustic_trace.glsl`
   causticTrace). Each body gets grids of rays across the sun's light, its part of
   the frame's rays by its size and, past some 15 m, its distance. What it bends,
   what it reflects where a ray first meets it, and what it reflects after that
   have grids of their own; where light can part into colours there is one for
   each third of the spectrum, all from the same places, so white light stays
   white. Wide water spends its rays on its ripples instead: each has the whole
   spectrum. The rays
   refract by Snell's law, lose what Fresnel's reflection and the glass's colour
   take, and go on through whatever else they meet. A roughness past what widens
   a patch (below) turns them by the GGX lobe. Where a ray could go either way,
   which it takes is spread evenly over those beside it, the same every frame.

   The rays start at whole multiples of a power of two across the light: they
   belong to the world, so their light holds still while the camera moves. A body
   up to 8 m in radius has one spacing, the same wherever the camera is and looks,
   until its number of rays is far from what is due; then it is led to the next.
   Wider ones, all the water there is as one, have too few rays to be dense
   throughout: the spacing grows with the distance from the camera, and up to
   sixfold where the light lands out of view. There the two powers of two around
   what is due are both traced, each weighted by how near it is, so nothing jumps
   from one to the next.
2. **Footprints.** Each ray carries how its point and direction differ from its
   neighbours' in the grid (ray differentials), through every surface, bumps
   included. Where it lands that is the patch it lights: rays side by side cover
   a surface without gaps where the light spreads, and make it sharp where it is
   focused. Bumps are read at the corners of each ray's cell, which it shares
   with the rays beside it, so that their patches join even where the bumps are
   finer than the rays; what a patch cannot follow of them softens it. The light's
   own size and a gloss widen the patch as well, rather than turn each ray by chance.

   The patch also carries how far its part of the spectrum lands apart. Where
   that is wider than the patch it is drawn as slices, each in its own colour
   (the CIE 1931 observer's, by index): a prism throws one continuous spectrum.
3. **Receivers** (causticReceive). The place and direction of what each pixel
   shows, behind the glass in front of it.
4. **Light** (causticSplat, causticMerge). Each landing is projected into the view
   and added to the pixels under its patch that show that surface. A wide patch
   goes into one of seven smaller pictures, each half the size of the one before,
   which are blended back smoothly, and is softened by a texel of it, or thin
   lines would flicker as the camera moves. Nothing is left to chance, which would
   show as static.
   A mirror's pixels, and those that show something through water or glass, do not
   lie where the straight line of sight leads. For them the same light is added
   to squares of the surfaces themselves, three to six pixels wide, in a hash
   table of this frame alone.
5. The opaque pass adds it, times the surface's diffuse colour. Glossy surfaces
   show no sharp reflection of it, and bounced light does not carry it on.

## Lamps

Of the sphere lights around the camera the 16 that matter most to the bodies near
it have rays (`causticLamps`): by how brightly they light one, how large it is
and how far it is from the camera. As others come near them in strength the last
of them fade, so none comes or goes at once. Each lamp and body it reaches has
grids over the faces of a cube about the lamp, each of one spacing as above, and
only where the lamp's cone and the body are. A ray has the lamp's light in its
direction (cone, IES profile, cookie) and its falloff over the whole way; the
lamp's size blurs it past the body.

With the sun, lamps get three tenths of the rays. A body next to a lamp (within
0.2 m, or within its shadow clearance) is its own bulb or cover, and passes its
light as any sheet. Light is counted in steps of the brightest's around, the
sun's or a lamp's on a body.

Rays start within 40 m of the camera. Glass outside passes
the sun as any sheet does, and the two blend at the edge.

## No light twice

What the rays bring, the other estimators leave out (`caustics.glsl`):

- Surfaces that bend the sun block the sun's shadow rays of the pixels.
- They block a lamp's shadow rays of the pixels as far as that lamp's light is
  traced there (`causticLampReach`), and pass the rest as any sheet does.
- Single sheets and panes bend nothing: shadow rays pass them, dimmed.
  Nor do they hold light in: one that stands in water, as an aquarium's wall
  does, passes the water's light straight on.
- A path that left a surface diffusely takes no reflection of the sun off a body
  whose reflections are traced; it would find them by chance, as fireflies.

The sun's shadow rays of what the camera sees meet such glass even with
`skipBlendedSecondaryRays`; bounce rays and the rays they send to the sun do not,
as that costs far more than the caustics.

## Code

`src/native/pathtrace/caustics.cpp`, `caustics_policy.h` (where the rays start),
`frame_tables.h` (sunKinds), and the shaders `caustics.glsl` and
`caustic_trace.glsl`. Tests: `tests/pathtrace/caustics.cpp` (sections by
`REMIX_TEST_CAUSTICS_ONLY`) and `caustics_policy.cpp`.
