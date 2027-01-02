# Glowing surfaces as lights

With `rtx.native.pathtrace.emissiveLights` every triangle that glows lights the scene: signs, lamps, screens. Each is a
light in the light tree (`scene/light_bvh.h`), with its radiance averaged over its texture (`scene/emission.cpp`). What a
surface shows does not depend on this.

`rtx.native.pathtrace.emissiveMergeDistance` (metres, 0 to 100, default 0: off) is for scenes with a great many of them.
A scene with 392,440 glowing triangles stood still for 1.4 s while their tree was built. Above 0:

- **Joined triangles.** Triangles of one surface in the same cell of about this size that face the same way are one lamp:
  one or two triangles (below) in their plane at their centre of light, as long and as wide as they spread, with the light
  of all (radiance times area, channel by channel). It never reaches past the outline of what glows, so it stands in no wall beside a
  sign and shines through none. Parts that are not one flat patch get a lamp each: faces more than 40 degrees apart,
  planes more than a sixteenth of the cell behind each other, parts more than a quarter of the cell from each other (a
  car's two tail lights). Faint ones, under a hundredth of the strongest within eight cells that faces the same way,
  give theirs to that one. A triangle as large as a cell stays its own light. The sum of a surface's light does not
  change. Skinned surfaces are thinned to about 1,000 triangles as before, not joined.
- **One or two triangles a lamp.** `rtx.native.pathtrace.emissiveLampsPerPatch` (1 or 2, default 2). One triangle covers
  only part of a rectangle, so what is within half a metre of a sign gets its light in the wrong place. With 2 a patch
  that two triangles cover at least a tenth wider, such as a flat sign or a strip, gets two that make up a parallelogram,
  with the same light and the same centre. One is left for patches up to a quarter of a cell long, for those with under a
  twentieth of the strongest's light within eight cells, and for shapes two would not cover better. Flat signs then have
  twice the lamps. It can be changed while running: the lamps there stay until the new ones are ready.
- **Estimates in the background.** Surfaces of more than 64 triangles, and more than 512 triangles in a frame, are
  averaged on a thread of their own, from a copy of the texels. Until that is done, a few frames,
  a new surface shines by an estimate from at most 128 of its triangles, spread over it and standing for all, 512 a
  frame. A mesh made anew every frame
  (flames, sparks) only ever has this one: in `tests/scene/emission.cpp` its light is within 11 % and costs 0.04 ms a
  mesh of 400 triangles. More than about a dozen such meshes that appear in one frame leave the rest dark in it. A
  surface whose glow changes shows its last light until the new one is ready. Dynamic textures are averaged at once.
- **Tree builds in the background** (`LightTreeBuilds`), above 4,096 lights. The tree goes on being updated while another
  thread builds it anew from a copy; the new one takes over with the changes made since.

What is left on the drawing thread, measured with 39,330 lights by `tests/scene/light_builds.cpp` on a busy desktop
processor: 0.02 ms for a frame with 120 moved lights, 0.2 ms when a surface appears, at most 3 ms when a build starts or
is taken over (2 of them a second at most). Two things still take longer: the very first tree (30 to 40 ms, while loading)
and a change of the whole light list (5 to 6 ms, when places for lamps run out or lights not seen for a long time are
dropped). The graphics card gets the whole tree again after a build, about 200 bytes a light.

## Signs at rest, flames and switching

- **At rest.** The lights of the kept static set are made once. A frame walks only the list of units that glow.
- **New meshes every frame** (flames, sparks). A new surface takes over the place of one whose mesh was destroyed, or of
  the same mesh under another identity (`LightGather::Run`), so the light list keeps its size and order and the tree is
  refitted. Before, each was added at the end and stayed there unlit for up to 30 s or more: 57,000 lights for 5,591 lit
  ones, and the moving part of the tree built again every frame. In `tests/scene/light_gather.cpp` (4,550 lights at
  rest, one or two such meshes a frame) gathering and tree take 0.04 ms a frame; before, 6.6 ms and 76,808 lights.
- **Lights that move** make the upper levels of the tree fit worse with time; they are grouped anew every 64 frames,
  less often above 4,096 moving lights.
- **Surfaces that are gone** are forgotten, also when their average was still being made. They used to be kept for good,
  and both caches that look through all surfaces every frame got slower for as long as the game ran.
- **Switched on, off, or to another distance**, only the lights are made again (`StaticScene::relight`). What is drawn
  stays, and switched off, the lights leave the tree in the same frame. The first time ever they are switched on, the
  renderer is prepared anew (its denoising needs a separate signal), and all geometry is loaded again at once. A game that
  wants them should start with them on.

## How exact the light is

Not merging (0) is the reference. Merging keeps the total light; near a sign its spread differs, as one triangle inside a
patch covers only part of it (at most about a third to two fifths of a square, and is as much brighter); two cover a
rectangle whole. Computed by `tests/scene/light_builds.cpp` for cells of 1 m, on a wall parallel to it, without shadows;
mean error where the light is over a tenth of the brightest, with `emissiveLampsPerPatch` 1 / 2:

| distance | flat sign 4 x 2 m | tube 4 m, 4 cm thick | corner sign 2 + 2 m | ring 1.6 m, band 15 cm | curved sheet 1.4 x 2 m |
|---|---|---|---|---|---|
| 0.1 m | 87 / 1 % | 48 / 0 % | 16 / 0 % | 64 / 64 % | 36 / 5 % |
| 0.25 m | 45 / 0 % | 23 / 0 % | 9 / 0 % | 29 / 29 % | 18 / 2 % |
| 0.5 m | 16 / 0 % | 9 / 0 % | 5 / 0 % | 12 / 12 % | 7 / 4 % |
| 1 m | 4 / 0 % | 3 / 0 % | 2 / 0 % | 3 / 3 % | 3 / 4 % |
| 2 m | 1 / 0 % | 1 / 0 % | 1 / 0 % | 1 / 1 % | 2 / 2 % |
| 4 m | 1 / 0 % | 0 / 0 % | 0 / 0 % | 0 / 0 % | 2 / 2 % |
| lamps | 8 / 16 | 32 / 64 | 8 / 16 | 4 / 4 | 4 / 8 |

Twelve signs of 3,200 triangles have 194 lamps with 1 and 386 with 2. A ring is a bent band in every cell, which neither
one nor two flat triangles cover.

Also less exact than a light a triangle: colours within a cell are mixed into one, the lamp of a curved patch is flat and
stands at its frontmost point (a two-sided curved sheet's is then shaded from behind by the sheet), and a small ring's
lamp (within one cell) stands in its middle. What is seen in reflections of smooth surfaces is the glowing surface itself, not the lamp.

A cell is the power of two nearest to the distance set, so 0.71 to 1.41 times it.

A distance of 1 m suits a street seen from the road. Larger ones make fewer lights, but light then comes from fewer
points and shadows of nearby signs get harder edges.
