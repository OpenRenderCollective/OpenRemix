# One-sided surfaces

A game draws many surfaces from one side only: the rasterizer leaves out their
backs, so terrain, houses and walls are open shells. The host says so with
`remixapi_InstanceInfo::doubleSided = 0`. The front is the side from which a
triangle's corners turn clockwise.

The camera never sees such a back. `rtx.native.pathtrace.solidBackFaces` says
what else passes through it:

| Value | The back of a one-sided surface stops |
|---|---|
| 0 (default) | nothing: every ray passes |
| 1 | rays towards the sun, the sky and lights, and the rays of volumetric light. RTX Remix's default (`rtx.enableCullingInSecondaryRays = False`) |
| 2 | those, and bounces, reflections, mirror images and the radiance cache's rays: all but the camera's line of sight |

With 0, sunlight falls through a hill onto the slope that should lie in its
shade. RTX Remix's bounce and mirror rays pass backs, as with 1.

- **The camera's line of sight** goes on behind glass, water, screens and ray
  portals, and still passes backs there. A mirror's image does not (2).
- **A back that a bounce meets** is shaded with its material, turned to the ray,
  and gives no light of its own.
- **Cutouts and blended surfaces** count alike: with their alpha test, or
  letting through what they transmit. Of one-sided ones the camera still sees
  the front only, as the game draws them.
- **A ray's start** is lifted off its surface on the side it was seen from, so it
  moves away from that surface's back.

What can become dark that should not: a light inside a closed one-sided shell (a
lamp within its housing), or a surface right behind the back of another that the
camera looks through (two sheets facing each other as one panel). Move the light
out of its housing, or draw the shell without shadows.

The test is in the ray's flags with `hardwareFaceCulling` (the default), and
shadow rays that end sooner are cheaper.

Code: `passesBacks` and `rayKind` in `pathtrace/shaders/pathtrace.comp`,
`trace::instanceFlags` (`pathtrace/tlas_policy.h`).
