# Caustics

Light through glass and water is bent together into bright spots and lines, and
leaves shadow where it is bent away from. Smooth metal, and faintly glass, throws
light onto what is around it. A path from the camera all but never finds the small
sun through glass, so the path tracer also traces paths the other way: from the
sun, through and off these bodies, onto the pixels where they land.

Every frame stands alone. Nothing is accumulated or stored in maps, so the light
has the picture's own resolution and moves with whatever moves it in the same
frame. Its noise is Ray Reconstruction's or the denoiser's to remove, as any
other light's.

It needs hardware ray queries; the raster and Metal backends have no caustics.
Only the sun's light is traced so far, not lamps'.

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
| Quality 0-2: 131, 393 or 1049 thousand rays a frame | `causticsQuality` | 1 |
| Dispersion 0-1: colour fringes; about 0.1 is real glass | `causticsDispersion` | 0 |
| Reflected sunlight | `causticsMirrors` | on |

The debug view **Object caustics** colours each body that takes part, and shows
the light they throw on what is around them.

## How it works

1. **Rays** (`caustic_trace.glsl` causticTrace). Each body gets a grid of rays
   across the sun's light, its part of the frame's rays by the square root of the
   angle it takes up around the camera. What it bends and what it reflects have
   a grid each, and with dispersion each colour. The rays refract by Snell's
   law, lose what Fresnel's reflection and the glass's colour take, and go on
   through whatever else they meet. A roughness spreads them by the GGX lobe.
2. **Footprints.** Each ray carries how its point and direction differ from its
   neighbours' in the grid (ray differentials), through every surface, bumps
   included. Where it lands that is the patch it lights: rays side by side cover
   a surface without gaps where the light spreads, and make it sharp where it is
   focused.
3. **Receivers** (causticReceive). The place and direction of what each pixel
   shows, behind the glass in front of it.
4. **Light** (causticSplat). Each landing is projected into the view and added to
   the pixels under its patch that show that surface. A patch over more than 64
   pixels lights a random 64 of them for all.
   What is seen through water or glass does not lie where the straight line of
   sight leads: from there the splat follows what the pixels do show to the one
   that shows the place (causticFind).
   For mirrors, whose pixels no landing can be projected to, the same light is
   gathered by place in a hash table of this frame alone, in squares five to ten
   pixels wide. It is softer there.
5. The opaque pass adds it, times the surface's diffuse colour. Glossy surfaces
   show no sharp reflection of it, and bounced light does not carry it on.

Rays start within 40 m of the camera, the denser the nearer. Glass outside passes
the sun as any sheet does, and the two blend at the edge.

## No light twice

What the rays bring, the other estimators leave out (`caustics.glsl`):

- Surfaces that bend the sun block the sun's shadow rays of the pixels.
- Single sheets and panes bend nothing: shadow rays pass them, dimmed.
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
