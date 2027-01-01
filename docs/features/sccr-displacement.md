# Height-map displacement (SCCR)

Materials with a height map can show real depth in the path tracer: bricks,
cobbles and bark stand out of their surface, hide each other and cast small
shadows. The method is SCCR (Silhouette Curvature-Corrected Cone Relief),
adapted from Remix Plus at commit 8086a7a1528, with TommyCreo21's update of it
(pull request 100, commit 6c07677fd38) (MIT; see
`src/native/scene/LICENSE-sccr.txt`). It has two layers:

| Layer | What it does |
|---|---|
| 1. Cone relief | A parallax march in the height map's texture space with relaxed cone stepping, a correction for the mesh's curvature and optional depth in world units. Every displaced surface. |
| 2. Shell tracing | A march in object space through prisms between a static mesh and an inner copy of it, across triangles. It stops the relief from sliding at large depths. Primaries and mirror (PSR) images only. Off by default. |

A silhouette keeps the mesh's own outline.

**Displacement is off by default** (`rtx.displacement.mode = 0`) until it has
been checked on GPUs. Turn it on with **Height-map displacement** in the
Materials tab (shell tracing: **Trace relief silhouettes on static meshes**;
every optional part at once: Quality **Max**), or `rtx.displacement.mode = SCCR`.
A host can set every `rtx.displacement.*` option with `SetConfigVariable`.

## Where it runs

| Backend / ray | Displacement |
|---|---|
| Path tracer, rasterized primaries (the default) | Layers 1 and 2, in `gbuffer.frag`, before the material is sampled, so albedo, normal, roughness and emission all come from the displaced texel. |
| Path tracer, traced primaries (Primary visibility: ray traced; re-queried film and decal pixels; layers behind translucent sheets) | Layer 1 only. |
| Path tracer, a PSR mirror's image | Layers 1 and 2 (`surfaceHit` in the PSR stage). |
| Path tracer, bounce hits | Flat, unless `rtx.displacement.enableIndirectHit` (slow). |
| Forward+, the raster fallback | Flat. The height map is ignored. |
| Metal | Flat. The shared tables and settings build there, but the G-buffer attachment and the specialization constant are not wired in `metal/tracer.mm`, and shell data is not uploaded. Not verified on a Mac. |

Cutouts (alpha-tested displaced materials) keep the mesh's UV for coverage, in
the prepass, the stable-depth pass and ray any-hit tests: the cutout's outline
does not move with the relief.

Displacement can be turned on and off in a running game: the height fields are
made then, and every tracing stage takes the variant that marches once it has
compiled (the picture stays flat until then).

### Compiled out while off

A stage is compiled for the settings, so what is off is not in it. Three
specialization constants (`relief.glsl`; the variants are `variantNoRelief*` in
`gpu.h`):

| Constant | Off while | Leaves out |
|---|---|---|
| 19 `displacementCapable` | `rtx.displacement.mode` is 0, or by the scene ([lean variants](gpu-optimizations.md)) | everything here |
| 20 `reliefSoftCapable` | `shadowSoftness` is 0 | the soft self-shadows |
| 21 `reliefWallsCapable` | `wallProjection` is 0 | the wall projection |

The rasterized G-buffer (`gbuffer.frag`) has them too. The edits of the height
maps, the third part that is for the look alone, run on the CPU and are in no
stage. 20 and 21 follow the settings only: a scene never asks for a compile
because of them. Changed in a running game, the stages that read the constant
compile in the background while the present ones go on. A stage that does not
read it (seen in its SPIR-V) is not compiled again. The other optional parts
are frame settings within the marching code.

## Material inputs

The RTX Remix inputs, on `AperturePBR_Opacity` in USD or on
`remixapi_MaterialInfoOpaqueEXT`:

| USD input | Meaning | Default |
|---|---|---|
| `height_texture` | the height map (white high, black low) | none |
| `displace_in` | depth below the mesh, in texture widths (the sign is ignored) | 0.05 |
| `displace_out` | height above the mesh, in texture widths | 0 |

Both depths are clamped to 0..65504 as in RTX Remix. A material displaces when
it has a height map, a depth above 0, is opaque, and is none of: a sprite
sheet, gradient-mapped, a portal rim, blended or colour-modulated, water, or
transmissive. The live material editor (Textures tab) can change both depths of
a material that has a height map; the override is saved with the others.

## Layer 1: cone relief

### Depth

The material depth is `H = (|displace_in| + displace_out) · displacementFactor`
(with the in and out factors), in units of the world size of one texture
repeat. With `L` the triangle's world units per UV (the larger of `|dP/du|` and
`|dP/dv|`), the relief's world depth is:

| Setting | UV offset at full depth | World depth |
|---|---|---|
| default | `v.xy / v.z · H` | `H · L` |
| `rtx.displacement.enableWorldUnitDepth` | `v.xy / v.z · H · clamp(R / L, 1/M, M)` | `H · L · clamp(R / L, 1/M, M)` |
| shell tracing | prisms of depth `D` | `D = H · R` |

`v` is the view direction in the parallax frame, `R` is
`rtx.displacement.referenceWorldUnitsPerUv` (256; see
[the reference size](#the-reference-size)) and `M` is
`rtx.displacement.maxWorldUnitDepthScale` (4). `tests/relief_depth_mapping.py`
checks the table. The march runs in the coordinates the material samples
(`uv · scale + offset` of its texture transform) and converts the result back
to mesh UV.

### The reference size

`R` is a property of a game's data: 256 is Remix Plus's default. In a scene in
metres it makes relief up to 14 m deep under shell tracing. Measure it: over the
triangles of the displaced materials, the larger of `|dP/du|` and `|dP/dv|` in
world units (what the shader calls `L`), weighted by area, and take the median of
the materials with the deepest relief.

### Cone maps

Built on the CPU in `scene/relief_maps.{h,cpp}` (not by GPU compute as in
Remix Plus), so Vulkan, software ray query and Metal share one implementation
that unit tests cover.

- The field is a derived texture: R the height on every mip, G the square root
  of the relaxed cone ratio at mip 0 (rounded down, so it stays conservative),
  G = 0 "take a linear step". Float sources give RGBA32F. Every other source gives BC5
  (a 4096 × 4096 field takes 21 MiB of video memory where RGBA8 took 85, and its CPU copy is
  released once uploaded): a BC4 or BC5 source keeps its own height blocks, any other's heights
  are encoded as BC4, and the cones are made from the heights as the blocks decode. A cone takes
  the greatest of its block's eight values that is not above it, so some cones are narrower.
- At material creation a map of 64 × 64 or less gets its full cones at once.
  A larger one gets coarse cones (one conservative cone per 8 × 8 cell) at once
  and its full cones from a background job; the materials using it are then
  replaced, as a re-created material would be.
- The generator (`scene/relief_cones.{h,cpp}`): a relaxed near field (radius 2
  texels, 4 ray steps per candidate) and beyond it a stackless branch-and-bound
  over a max-height pyramid.
- Results are cached on disk in `<REMIX_CONFIG_DIR or ./openremix>/cache/relief_cones`
  (`rtx.displacement.coneMap.cachePath` overrides it), keyed by the source's
  hash, size, levels and generator parameters, and trimmed to
  `rtx.displacement.coneMap.cacheMaxMB` oldest first.
- No cones (the field is the height alone, linear steps) for maps over
  `rtx.displacement.coneMap.maxResolution`, dynamic textures, and BC maps whose
  pixels were already released after upload. BC maps are decoded to 8 bits.

### Edited height maps

Off by default, and **for the look, not for the light**: the relief drawn is no
longer the height map's. `scene/relief_edges.{h,cpp}` edits the heights before
the cones are made, so the march, the shadows, the shell and every mip level
see the same relief, and a frame costs no more than without.

- **`coneMap.softenSteepEdges`**: a cliff becomes a slope of at most
  `softenMaxAngle` (35°) at a curve of 1. The height may change by
  `s = tan(angle) / (depth · texels)` per texel, and an edge reaches
  `(s · d)^softenCurve` below itself `d` texels away (0.7: steeper at the edge,
  flatter at the foot), at most 128 texels. `softenCut` 0 fills the foot, 1 cuts
  the top, between them it does both. Edges lower than `softenMinHeight` stay.
- **`coneMap.smoothWallFaces`**: texels steeper than `smoothWallAngle` (12°) take
  the mean along their side, `smoothWallRadius` (8) texels either way. Grooves
  that a march draws down a steep side go, the side keeps its place.

The angles are those of the relief as drawn, so they need its depth: the
material's `displace_in` and `displace_out` with the displacement factors, and
with world-unit depth also `R / coneMap.worldUnitsPerUv` (0: 1), the world size
of a texture repeat a map cannot know. Each depth a map is used with has a field
and a cache file of its own. Maps over 64 × 64 are edited by the background
thread and sampled as they are until then: 0.4 s for 2048 × 2048 with both edits
on one thread of a desktop processor, before its cones. Every change of a
setting makes all fields again. A depth changed in the live material editor
keeps the edit of the material's own depth. The edits need `coneMap.enable`.

### The march

```
dirUv   = −v.xy / v.z · H · depthScale
start   = (uv − dirUv · meshDepth, 0)
// first coneSteps (16) steps:
advance = max(c · gap / (|dirUv| + c), minStep)
// then linear steps of 1/N, N = mix(maxIterations, maxIterations / 4, |v.z|)
// refinement: binarySteps − 1 bisections, one false-position step, then a secant
```

- **Step LOD:** no step is shorter than one pixel footprint along `dirUv`; the
  march is skipped under 0.25 footprint (`rtx.displacement.enableStepLod`,
  `stepLodScale`).
- **Curvature correction:** the relief lies on a half-strength Phong patch per
  triangle (Boubekeur and Alexa 2008). Its height and slope fold into the ray as
  `τ = βt + α` (β clamped to [0.5, 2]); its quadratic term offsets the field and
  narrows the cones to `c′ = c / (1 + c·|∇|)`. The patch moves the relief by at
  most half its depth.
- **Depth offset** (`rtx.displacement.enableDepthOffset`, on): the depth and
  motion guides the denoisers and upscalers read are moved to the relief point
  (`max(t + offset, t / 2)` along the view ray). Shading and shadow rays keep the
  mesh point.
- **Self-shadows** are marched top-down from where the light ray enters the
  field, softened by `saturate(1.5 − (texelDepth − hit) / minStep)`. Direct
  light on primaries uses full detail; light on bounce surfaces and the first
  bounce leaving a displaced primary use a coarse march of
  `indirectShadowSteps` at a footprint mip.

### Soft self-shadows, distance fade and wall textures

All off by default, and all in both layers unless noted.

- **`shadowSoftness`** (degrees, 0 off, at most 45): a light ray that passes
  close above the relief is darkened as if the light reached this many degrees
  further down: `min(gap / (remaining · tan(a) (1 + cot² e) / cot e + w))` over the
  march's samples, `e` the light's elevation (60° at most) and `w` half a camera
  pixel. **This is for the look, not for the light:** the sun is 0.53° across and
  its rays are already spread over its disk, so its true penumbra is there with
  0. The softness comes on top of it and only ever darkens outward from the hard
  edge. Occluders that reach the very top of the height map give little of it:
  the march starts there and has no samples above them.
- **`distanceFadeStartPixels`, `distanceFadeEndPixels`** (0 and 7; off unless
  start is above end): layer 1's depth falls to nothing while the parallax the
  relief can show (`depth · clamp(tan(view angle), 1, 10)` over a pixel's size)
  falls from start to end. A flat surface costs no march. It is wrong by up to
  the start's number of pixels. The shell is not faded: `shell.minDepthPixels`
  hands it over.
- **`wallProjection`** (0 or 3): on steep sides one texel of the normal map
  covers a long stretch of wall. The normal is read there again on the planes
  that stand along U and V, at the texture's own scale down the wall, and
  blended by how the relief faces each plane. Colour and roughness keep their
  stretched texels. Only the rasterized G-buffer has it, so
  mirror images and surfaces seen through glass keep the plain normal. Up to
  two more normal map samples and three height samples a displaced pixel.

The G-buffer gains one RGBA32UI attachment (`primaryRelief`, set 0 binding 17)
holding the displaced UV, the triangle, the surface and the depth offset, from
which the shadow and debug code rebuild the march's frame.

Mode 1 (RTX Remix's RaymarchPOM number) runs the same march with the cones
ignored, to compare against. Mode 2 (QuadtreePOM) is SCCR. RTX Remix's stock
RaymarchPOM and QuadtreePOM are not ported.

## Layer 2: shell tracing

At larger depths a texture-space march slides across the surface as the camera
moves: it reads UVs that belong to neighbouring triangles, facing other ways or
across UV seams. Shell tracing marches through the volume between each triangle
and an inner offset copy of it instead, so the relief stays put on the mesh.

### Shell data

Built on the CPU (`scene/relief_shell.{h,cpp}`) for static meshes drawn with a
displaced material. Skinned and animated meshes keep layer 1. The data is cached
by mesh content and weld setting, capped by `rtx.displacement.shell.maxMB`
(least recently used out; over the cap, a mesh is retried after 60 frames), and
read by the shaders through its device address (`Surface.shell`).

No frame waits for it (`scene/relief_shell_builds.{h,cpp}`):

- **One thread of its own**, at the lowest priority, reads the mesh, hashes and
  builds it, the nearest first. Equal content is built once. The thread starts
  with the first mesh that needs it. Until its data is there a surface has
  layer 1.
- **Only what is near enough:** no pixel reads the data beyond
  `shell.maxDistance` (measured from the camera along the ray), so a mesh is
  built when its box is within that distance, a tenth more, and the way the
  camera goes in 1.5 seconds (at most `shell.maxDistance` once more). Each frame
  looks at a sixteenth of the kept static instances (at most 2,048) and at all
  others. What is built stays, under the cap, when the camera goes on.
- **To the card a part a frame:** at most 32 meshes and 1 MB
  (`shell.buildTrianglesPerFrame` can lower it), and only what the frame's new
  meshes leave of 8 MB. After 60 frames without room 256 KB go all the same. It
  is a storage buffer; there is no acceleration structure to build.
- **Changes meanwhile:** a mesh that is gone is not built, or its data is thrown
  away. Turning shell tracing off or changing the corner join ends the running
  build and forgets the queue. A swapped replacement is a mesh of its own.

**The change from layer 1 to the shell** happens unseen where the data is there
before the mesh comes within the hand-off distance: from there on it changes
with the distance as it always did. It can be seen where the camera starts or is
put close to a mesh, after shell tracing is turned on, and when the builder is
late. Then, in one frame, within the hand-off distance: the relief moves by up
to its parallax near triangle edges and texture seams, the hit's depth follows
the new position, and the relief's own shadow comes from the shell's march. Flat
stretches, where both layers agree, keep their picture.

Layout version 4. It is Remix Plus's version 3 but for the last range, which
held a welded id that nothing read:

| Range | Content |
|---|---|
| 4 dwords | header: triangle count T, vertex count V, flags (version in bits 0-7, weld mode in bits 8-11, problem flags from bit 16), depth-limit scale |
| 3T words | neighbour per edge: triangle in bits 0-29, its edge slot in bits 30-31; boundary kinds `0xFFFFFFFF` open, `0x3FFFFFFF` non-manifold, `0x7FFFFFFF` flipped winding, `0xBFFFFFFF` degenerate direction |
| 2V words | word 0 the welded direction (octahedral 16 + 16-bit snorm); word 1 the fold guard's two depth limits (half floats) and flags |
| V words | the distance to the mesh's nearest border, along the mesh, in object units (float; infinite on a closed mesh) |

- **Welding:** equal positions, or a grid of `rtx.displacement.shell.weldEpsilon`
  (**Corner join** in the panel). Directions are angle-weighted sums of face
  normals, summed in fixed point so the order does not matter.
- **Fold guard:** per corner, the depth at which the prism would have lost 75 %
  of its volume, so thin parts and sharp corners do not fold the inner shell
  through itself.
- **Closed bodies:** the fold guard keeps each prism valid, but not a stone in
  shape: relief half as deep as the stone sinks its edges and outline out of
  their places, and gaps open along them. So relief on a closed part of a mesh
  is at most a tenth of its size (3 · volume / area, the radius of a ball),
  against and along the directions, the same on the whole part. A part counts as
  closed while its triangles' area vectors sum to at most a quarter of its area:
  stones, also with an open underside, and tubes, but not ground. The cap is
  part of the fold guard's limits, so `shell.foldGuard` off removes it too.
- **Border distance:** from every side without a usable neighbour (all four
  boundary kinds) outwards from triangle to triangle, as a front that crosses
  each triangle in its own plane. It takes about half as long again as the rest
  of the build, on the builder's thread. Near the middle line between two
  borders it comes out up to 15 % short, so the relief there is a little
  shallower.

### Relief at the mesh's borders

A game splits a cliff into one mesh for each material. The pieces meet edge to
edge, and each marches through its own shell only. If the relief kept its depth
up to such an edge, the piece would end in an open side as deep as the relief,
and a ray under the surface would leave through it: past the neighbour, to the
sky, where the neighbour turns its back (an overhang), or on to layer 1, which
showed as dark quads with straight edges.

So the relief runs out before the border. Its depth is multiplied by a share
that is 0 on the border and 1 from `shell.borderFade` times `D` inwards (`D` by
default). No ray can leave through the side then, and both pieces meet in the
mesh's own edge.

- **Only at real borders.** Triangles that share an edge by position are
  welded, also across a seam in the UVs or normals, and keep their full relief.
- **The same share for both triangles of an edge**, so the relief stays closed.
  The distance is linear in a triangle. A side that joins two border corners
  through the inside gets a bump, or a quad, with all its corners on the
  border, would be flat. A single loose triangle is flat.
- **Only the camera sees the fade.** Its cone steps count the fade's slope, so
  they stay conservative. The shadow march goes through the whole relief: the
  fade raises a strip along every border by up to `D`, and at a low sun that
  ridge laid large dark patches with straight edges on the ground beside it.
  Within the strip a shadow is therefore that of a point up to `D` deeper than
  the drawn one, and light that leaves through the border is lit from there on.
- **Layer 1 has no fade.** The flat skip and the distortion limit therefore
  leave fading triangles to the shell. Where the shell hands over by distance or
  by `minDepthPixels`, the fade ends with it.
- **What it changes:** relief near borders is shallower than the height map
  says, over the strip of that width, and an outline along a free edge of a
  mesh is straight.
- **`shell.borderFade` 0** brings the open borders back.

### The march

Prisms are `X(b, h) = Σ bᵢ · (pᵢ − h · sᵢ)`, with `sᵢ` the welded direction
scaled to `D` and capped by the fold limit; h = 0 is the mesh, h = 1 the inner
triangle.

- Each step inverts the prism map with a Newton solve (at most 3 iterations,
  warm-started); the step is the smallest of a cone step, half the shortest
  edge and the prism exit.
- Leaving a prism through a side moves into the welded neighbour. Budgets:
  `shell.maxPrisms` (32) prisms, `shell.maxSteps` (128) steps.
- On a hit, the pixel takes the hit triangle's UV, normal and tangent frame, and
  its UV gradients are scaled by the two triangles' density ratio. The record
  marks it as a shell pixel; the depth offset is the march distance.
- Any other outcome (leaving the shell, a boundary, a budget, a failed solve, a
  hit triangle more than 60° off the entry triangle) falls back to layer 1 at
  the original hit. So does everything beyond `shell.maxDistance`, where `D`
  covers less than `shell.minDepthPixels` (1) pixels, and what the flat skip and
  the distortion limit hand over (below).
- **Grazing steps:** with `shell.grazingMaxSteps` above `shell.maxSteps`, the
  step budget rises linearly in the sine of the view's angle, from `maxSteps` at
  `shell.grazingAngle` (20°) to `grazingMaxSteps` along the surface.
- While shell tracing runs, layer 1 uses world-unit depth with the mesh at the
  top of the relief, so the two layers agree at the hand-off.
- **`shell.followWorldUnitDepth`** lets `enableWorldUnitDepth` decide the depth
  in both layers instead: `D` is then layer 1's depth on the triangle the ray
  enters. Without world-unit depth, it steps where the texture density changes
  between triangles.

### Handing over to layer 1 sooner

These trade a set error for speed:

- `shell.minDepthPixels`: relief less than this many pixels deep.
- `shell.flatSkipMaxErrorPixels` (0: off): triangles, none in the border fade,
  where layer 1 draws the relief within this many pixels of where the shell
  does. Along an edge of length `e` over which the shell's direction turns by `θ`, with `r = cot(view
  angle)`, the difference is at most `D · sin θ · (D r / e) · (1 + r · cos / 2)`:
  the turn of the relief's direction and the bend of the mesh itself. Such
  pixels take the shell's direction at the hit as layer 1's normal
  (`flatSkipShellFrame`) and keep the shell's sun and sky shadows
  (`flatSkipShadows`), where the relief point lies in the triangle.
- `shell.distortionLimit` (0 or 1: off): triangles whose inner copy has an edge
  longer or shorter than the mesh's by more than this factor, where the shell
  would smear the texture. The shell stays for views under
  `shell.distortionKeepAngle` (20°), at open edges of the mesh and where the
  relief fades out towards them. This one is
  a choice between two approximations, not a speed-up with a known error: it
  switches whole triangles, and where a band of them ends the pattern may break
  along a dead straight line.

Two of these differ from Remix Plus (at 6c07677fd38). The figures are for the
cylinder in `tests/pathtrace/relief_shell_march.cpp`, which checks ours; its
own formulas were put in a copy of that test:

- Its flat skip is called an upper bound there but counts `D · sin θ · min(1,
  D r / e)` with the longest edge and leaves the mesh's bend out. Asked for 1
  pixel, layer 1 was up to 9.6 pixels off on even triangles and 28.8 on long
  thin ones; with the estimate above, 0.54. Fewer triangles are skipped.
- Its distortion limit measures `e + f`, a copy outside the mesh, while the
  inner copy lies at `p − s`, so its edges are `e − f`. At `D` 0.4 of the
  radius the inner copy is squeezed 1.67 times, and it finds 1.40.

### Shell self-shadows

Sun and sky light march outward from the relief point through the same prisms,
at most `shell.maxShadowPrisms` (4), in linear steps (cone steps only when every
cone in use is conservative). An exit or a budget limit counts as lit. The
scene's shadow ray then starts at the shell exit, lifted along that triangle's
normal. Local lights, the first bounce and coarse queries use the texture
self-shadow in the frame of the triangle the relief point lies in.

## Settings

The RTX Remix names (`rtx.displacement.*`), as the subsurface settings keep
theirs, so a settings file works in both. The panel's **Quality** combo sets the
march budgets together:

| Quality | Shell steps | Shell prisms | Shadow prisms | Cone steps | Refinement steps | Shadow cone steps | Bounce shadow steps | Hand-off (× reference) | Step LOD scale |
|---|---|---|---|---|---|---|---|---|---|
| High (defaults) | 128 | 32 | 4 | 16 | 5 | 8 | 2 | 7.8125 (2000 at 256) | 1.0 |
| Medium | 96 | 24 | 3 | 12 | 4 | 6 | 1 | 5.859 | 0.75 |
| Low | 64 | 16 | 2 | 8 | 3 | 4 | 1 | 3.906 | 0.5 |
| Max | 32, up to 128 along surfaces | 24 | 3 | 12 | 4 | 6 | 1 | 13.67 (3500) | 0.75 |

**Max** is Remix Plus's level of that name: it also turns on every optional part.
Shell tracing, `enableStableFrame`,
`shell.followWorldUnitDepth`, `shell.minDepthPixels` 8,
`shell.flatSkipMaxErrorPixels` 1 (with both of its options),
`shell.distortionLimit` 1.2 at every angle, `shadowSoftness` 3,
`wallProjection` 3, `coneMap.softenSteepEdges` (35°, curve 0.6) and
`coneMap.smoothWallFaces` (12°, 4 texels); `enableWorldUnitDepth` off. It is not
the truest level: the soft shadows and edited height maps are for the look, it
may be 8 pixels of depth or 1 pixel off where it hands over, and relief is as
deep as each surface's own texture size makes it, with a step where that
changes. High with shell tracing on is truer to the height map.

Choosing High, Medium or Low puts all of these back to their defaults and turns
shell tracing and the stable frame off. Both can be ticked on again and the level
keeps its name; any other change shows **Custom**.

OpenRemix has no global graphics preset, so the levels are set from the panel
only.

| Setting | Meaning | Default |
|---|---|---|
| `mode` | 0 off, 1 the plain march (comparison), 2 or 3 (`SCCR`) cone relief | 0 |
| `enableDirectLighting`, `enableIndirectLighting` | self-shadows from direct light; coarse ones from bounced light | on, on |
| `enableIndirectHit` | bounce hits march too | off |
| `enablePSR` | a displaced surface may be a PSR mirror (reflecting without its relief) | off |
| `displacementFactor`, `displacementInFactor`, `displacementOutFactor` | multiply every depth | 1 |
| `maxIterations`, `coneSteps`, `binarySteps`, `coneShadowSteps`, `indirectShadowSteps` | march budgets | 64, 16, 5, 8, 2 |
| `enableStepLod`, `stepLodScale` | footprint step LOD | on, 1 |
| `enableStableFrame` | the flat triangle's frame instead of the smooth normal | off |
| `enableCurvatureCorrection`, `curvatureScale` | the Phong-patch correction | on, 1 |
| `enableWorldUnitDepth`, `referenceWorldUnitsPerUv`, `maxWorldUnitDepthScale` | world-unit depth | off, 256, 4 |
| `zeroPlane` | where the mesh sits in the relief, 0 top to 1 bottom; below 0 the material's own split | −1 |
| `indirectShadowFootprintScale` | footprint of coarse shadows | 1 |
| `enableDepthOffset` | relief depth in the depth and motion guides | on |
| `shadowSoftness` | degrees added round the light for the relief's own shadows (for the look) | 0 (off) |
| `wallProjection` | 3: the normal map projected onto steep sides | 0 (off) |
| `distanceFadeStartPixels`, `distanceFadeEndPixels` | relief fades to flat between these many pixels of parallax | 0 (off), 7 |
| `coneMap.enable`, `coneMap.quality` | cone maps; quality 1 coarse cones only | on, 0 |
| `coneMap.maxResolution`, `coneMap.nearRadius`, `coneMap.rayStepsPerCandidate` | generator limits | 4096, 2, 4 |
| `coneMap.softenSteepEdges`, `coneMap.softenMaxAngle`, `coneMap.softenMinHeight`, `coneMap.softenCurve`, `coneMap.softenCut` | steep edges widened into slopes (for the look) | off, 35, 0, 0.7, 0 |
| `coneMap.smoothWallFaces`, `coneMap.smoothWallAngle`, `coneMap.smoothWallRadius` | grooves of steep sides evened out (for the look) | off, 12, 8 |
| `coneMap.worldUnitsPerUv` | world size of a texture repeat the edits' angles count with, with world-unit depth | 0 (the reference) |
| `coneMap.replacementTextures` | read and without effect: every height map has cones here | off |
| `coneMap.enableDiskCache`, `coneMap.cachePath`, `coneMap.cacheMaxMB` | the disk cache | on, (config folder), 1024 |
| `shell.enable` | shell tracing (needs mode SCCR and a reference size above 0) | off |
| `shell.maxDistance`, `shell.maxSteps`, `shell.maxPrisms` | hand-off distance and march budgets | 2000, 128, 32 |
| `shell.foldGuard`, `shell.shadows`, `shell.maxShadowPrisms` | fold guard; shell shadows and their budget | on, on, 4 |
| `shell.grazingMaxSteps`, `shell.grazingAngle` | more steps for views along the surface | 0 (off), 20 |
| `shell.minDepthPixels` | the least depth in pixels the shell marches | 1 |
| `shell.flatSkipMaxErrorPixels`, `shell.flatSkipShadows`, `shell.flatSkipShellFrame` | layer 1 where it looks the same within this many pixels; its shadows and direction there | 0 (off), on, on |
| `shell.distortionLimit`, `shell.distortionKeepAngle` | layer 1 where the shell stretches the texture by more than this; the view angle under which the shell stays | 0 (off), 20 |
| `shell.borderFade` | how wide the relief runs out towards the mesh's borders, in relief depths; 0 leaves them open | 1 |
| `shell.followWorldUnitDepth` | world-unit depth stays a choice with shell tracing | off |
| `shell.weldEpsilon`, `shell.maxMB`, `shell.buildTrianglesPerFrame` | welding grid; memory cap; the most triangles' data copied to the card a frame | 0, 128, 500000 |

RTX Remix's `generateTexelsPerFrame`, `bakeTexelsPerFrame` and `bakeNow` have
no equivalent: cones are made by worker jobs. `enableNEECache` and
`enableReSTIRGI` are not ported.

## Debug views

`rtx.native.pathtrace.debugView`:

| View | Name | Shows |
|---|---|---|
| 16 | Displacement cone ratio | `sqrt(cone ratio)` at the displaced texel as grey; blue no cone there; red a field without cones |
| 17 | Displacement cone error | texels between the displaced UV and a 1/256-step linear march, both at full detail: green 0, red 2+ |
| 18 | Displacement depth scale | texture density against the reference: green equal, red denser (full at 4×), blue stretched (full at 1/4), magenta unknown |
| 19 | Relief silhouette edges | how the shell's triangles join: edges and boundary kinds |
| 20 | Relief silhouette steps | shell march work per pixel, green (little) to red (the whole budget) |
| 21 | Relief silhouette triangles crossed | prisms the shell march crossed, up to the budget |
| 22 | Relief silhouette result | how the shell march ended: green met the relief, red an open edge, yellow left through the surface, magenta out of budget |
| 23 | Relief silhouette shadow steps | the sun's shell shadow march per pixel |

Black means the pixel does not displace (or, in view 23, is not a shell pixel),
dark red that displacement is off, and in views 19-23 purple that shell tracing
is off. Views 19-22 come from the G-buffer, so with traced primaries they show
the plain albedo. The diagnostics panel's help text gives every colour.

## Differences from Remix Plus

- Cone maps and shell data are built on the CPU (worker jobs and the mesh
  conversion), not by GPU compute passes.
- The stock RaymarchPOM and QuadtreePOM modes are not ported; mode 1 is the
  SCCR march without cones, for comparison.
- Traced primaries get layer 1 only; cutouts keep the mesh UV.
- Relief runs out towards the mesh's borders (`shell.borderFade`). Remix Plus
  keeps its full depth there, with an open side. The shadow march has no fade in
  either.
- Relief on closed bodies is capped by their size; Remix Plus has the fold
  limits alone.
- Remix Plus's carved outlines (`shell.continueAtExits`) are not ported: a
  rasterized G-buffer has no ray to carry on.
- The flat skip's estimate also counts the bend of the mesh and every edge's
  own length. Remix Plus's estimate counts the turn over the longest edge, at
  most one triangle; on the unit test's cylinder of long thin triangles it let
  layer 1 be up to 29 pixels off for 1 asked, ours 0.54. Ours therefore skips
  fewer pixels.
- The distortion limit measures the inner triangle (`e − f`). Remix Plus adds
  where the shell subtracts, and so measures an outer one.
- With `followWorldUnitDepth`, shell shadows take the depth of the triangle the
  relief point lies in, not of the one the view ray entered: the G-buffer does
  not hold it. The shadow depth is off where the texture density changes
  between the two.
- The height map edits run on the CPU and count the in and out factors and the
  shell's world-unit depth in the relief's depth. Remix Plus counts neither.
- Wall projection uses the texture's true world size along U and along V;
  Remix Plus takes the larger of the two for both.
- The shell shadow march runs for the sun and sky only.
- With deferred wavefront shadows the scene shadow ray keeps its usual origin
  instead of the shell exit.
- Forward+ and Metal render displaced materials flat.

## Status

Unit-tested on the CPU: cone kernel, height map edits, fields and their cache,
both marches with their shadows, shell data, depth mapping and quality levels.
Layer 1 has run in a game on an NVIDIA card (debug view 16 shows the displaced
surfaces). The parts from Remix Plus's update (everything under Max) compile for
every path tracer stage and have not run on a card yet. Costs have not been
measured.

## Sources

- `src/native/scene/relief_cones.{h,cpp}`, `relief_edges.{h,cpp}`, `relief_maps.{h,cpp}`, `relief_shell.{h,cpp}`
- `src/native/pathtrace/shaders/relief.glsl`, `relief_shell.glsl`
- Tests: `tests/scene/relief_cones.cpp`, `relief_edges.cpp`, `relief_maps.cpp`, `relief_shell.cpp`;
  `tests/pathtrace/relief_march.cpp`, `relief_shell_march.cpp`;
  `tests/relief_depth_mapping.py`
