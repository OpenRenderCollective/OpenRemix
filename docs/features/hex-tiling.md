# Hex tiling

A ground, rock or water texture that repeats many times shows its repetition as a
grid of the same stones, stains or waves. Hex tiling cuts the texture into
hexagonal cells, each showing it from a place of its own, and mixes neighbouring
cells at their borders. No new textures are needed. It is set per material and off
by default.

The method and its maths are Remix Plus's
([RemixProjGroup/dxvk-remix](https://github.com/RemixProjGroup/dxvk-remix) #114, by
sparkles, GitHub Kim2091; used with permission, MIT header kept in
`pathtrace/shaders/hex_tiling.glsl`). The grid is the one of Heitz and Neyret, 2018,
"High-Performance By-Example Noise using a Histogram-Preserving Blending Operator".

## Using it

- **USD:** attributes on the material's shader prim, beside its `inputs:`
  ([material extensions](usd-material-extensions.md)). `openremix:hexTiling:cellSize`
  alone switches it on:

  ```usda
  float openremix:hexTiling:cellSize = 0.5
  ```

- **API:** `remixapi_MaterialHexTilingEXT` in the pNext chain of an opaque or
  translucent `MaterialInfo`.
- **Panel:** the Textures tab, "Hex Tiling", for a texture picked in the picture. It
  saves with the other material overrides.

| USD attribute | API field | Default | |
|---|---|---|---|
| `openremix:hexTiling:cellSize` | `cellSize` | 0 (off) | A cell, in repeats of the texture (0.05 to 16). 0.5 is a good start; smaller hides more, larger keeps big shapes whole. |
| `openremix:hexTiling:blendSharpness` | `blendSharpness` | 16 | How narrow the borders are (1 to 64). Waves have no edges to hide and look best around 5. |
| `openremix:hexTiling:heightInfluence` | `heightInfluence` | 32 | On a displaced material, how much the height map decides which cell shows at a border (0 to 62): stones then stay whole. |
| `openremix:hexTiling:rotate` | `rotate` | off | Also turns each cell by an angle of its own. Only for textures without a direction. |

`rtx.native.pathtrace.hexTiling` (Materials, "Hex tiling") switches all of it off
in the path tracer, to compare.

Good: sand, gravel, dirt, grass, rock, plaster, rust, water. Bad: bricks, planks,
tiles, weaves, text, and anything else with lines that must go on.

## What is covered

- Albedo, normal, roughness and metallic maps, and the height map of a displaced
  material ([SCCR](sccr-displacement.md)): the march, its self-shadows and the maps
  all see the same cells. Cones reach only as far as the next cell's border.
- Water with Source's normals (`remixapi_MaterialNormalEncodingEXT` 5), every
  scrolling layer with its own cells. The cells move with the layer, so waves keep
  their direction also in turned cells. Caustics follow. Of a translucent material
  only the normal map is tiled, and light that has bounced reads it untiled.
- Normals of a turned cell are turned back into the surface's tangent frame before
  they are mixed.
- Path tracer: camera rays, the raster primary pass, reflections and bounces.
  Forward+: opaque surfaces and water, without the height map at the borders.

## What is not

- Surfaces that are blended (water and glass aside) or alpha tested, decals, sprite sheets, textures that are
  clamped or mirrored, and materials with an emissive texture, a gradient map,
  a modulation texture or a flow map: the setting is ignored there.
- OpenPBR layer maps, film thickness and subsurface maps are read untiled.
- The shell of SCCR displacement (`rtx.displacement.shell.enable`): surfaces with
  hex tiling take the parallax march instead.
- The plain raster fallback, Forward+'s baked lighting, and RTX Remix's own runtime
  (which has categories for it).
- Metal shares the shaders and the surface record, but was not built or tried.

Cells follow the texture coordinates: where two meshes meet and their coordinates
do not go on into each other, the cells do not line up. A border mixes two or three
unrelated places, so contrast is a little lower there. (Water's waves are scaled by
the length of the weights and keep their height.)

## How

A surface's settings are one word of its record (`TraceSurface::relief[3]`,
`scene/hex_tiling.h`), which was unused: no record grows, and a surface without hex
tiling costs one comparison per map. `hexCells` finds the triangle of the grid
around a point and weighs the cells at its corners by the barycentric coordinates
raised to the sharpness; cells below 1/256 are not read, so most of a surface takes
one read per map. `hexCell` hashes a cell's integer coordinates to its offset and
angle and gives the coordinates relative to its centre, which stay small however far
the point is from the origin. Gradients turn along and are otherwise those of the
untiled coordinates, so the mip level does not jump at a border.

Remix Plus picks one of the cells at random where light bounces. Here bounces mix
them on opaque surfaces as the camera does: there is no noise to hide and no random number to spend.
