# Path tracing without ray queries

On a device without `VK_KHR_acceleration_structure` and `VK_KHR_ray_query`
(GTX 16 series and Quadro T class, older AMD and Intel GPUs) the path tracer
runs the same passes over acceleration structures built on the CPU and
traversed by the shaders. `runtime/device.cpp` selects it; nothing else
(Forward+ ray effects, traced particles, the NUMOS sky, opacity micromaps)
uses it, and those stay off there.

- `REMIX_SOFTWARE_RAY_QUERY=1` uses it on a device with ray queries too
  (comparison and diagnosis); `=0` never does, so such a device rasterizes.

## How it works

- **Structures** (`pathtrace/software_bvh.h`): TinyBVH (`third_party/tinybvh`)
  builds a two-child BVH per mesh and one over the instances; both are packed
  into 16-byte words whose nodes hold their children's bounds. A bottom
  level's leaves are triangles (vertex, two edges, primitive and geometry
  index, opaque flag); the top level's are instances (both transforms,
  custom index, mask, flags, the bottom level's buffer address).
- **Bottom levels** are built with the mesh conversion on the workers
  (`convertMesh`). A deforming view keeps its tree
  (`MeshView::softwareBuilder`) and refits it while its topology stays the
  same, a skin without limit and other deformations 60 times in a row, as
  the hardware policy; a refit moves the tree's bounds in a fiftieth of a
  build's time. Skinning stays on the CPU (`REMIX_GPU_SKINNING` has no
  effect).
- **Top levels** are built on the render thread from the same
  `VkAccelerationStructureInstanceKHR` records a hardware build takes, whose
  reference is the bottom level's buffer address, and uploaded whole whenever
  the TLAS policy asks for a build or an update; an update keeps the tree
  and moves its bounds (`Tlas::softwareBuilder`).
- **Shaders**: every stage built from `pathtrace.comp` has a "software" twin
  (`scripts/shaders/generate.py`, `SOFTWARE_RAY_QUERY`), which
  `trace::shader()` returns in this mode. `shaders/software_ray_query.glsl`
  defines the `rayQuery*EXT` names over the structures, so the query sites are
  the hardware ones: candidates for non-opaque triangles, opaque ones
  committed in traversal, instance masks and flags, ray flags, front faces.
  Bindings 0 and 1 are the top levels' first words instead of acceleration
  structures.
- The front face is the extension's: the one whose normal `e1 x e2`, in the
  bottom level's own coordinates, points towards the ray's origin, reversed
  by the instance's `TRIANGLE_FLIP_FACING` flag. With the opposite rule the
  one-sided instances traced with back-face culling (Source displacements)
  and one-sided sheets were only seen from behind. A candidate as far as the
  committed hit is still reported, for sheets drawn on a surface's own
  triangles.
- One traversal stack serves every query of a shader. A stack in each query
  gave each of the megakernel's 132 inlined query sites its own storage: on a
  Quadro T1000 the tracing passes took 31.8 ms with it and 13.2 ms without.
- The twins are optimized within each function and nothing is inlined
  (`SOFTWARE_PASSES` in `scripts/shaders/generate.py`): `spirv-opt -O` runs
  out of IDs and memory on them (27 GB reached). The driver inlines every
  call itself; its first compile of a stage takes minutes and is cached, and
  frames are rasterized until the requested configuration is ready. See the
  measurements below for what was tried.
- The static and the dynamic scene share one query call site
  (`SOFTWARE_SCENES` in `pathtrace.comp`): a loop over the structure mask
  where the hardware stages query each scene in turn. The traversal is
  inlined at every site, and the driver's compile time grows faster than the
  code (below).
- No lean lighting variants (the stages without paint and subsurface
  scattering): one compiles for as long as the full stage and traces no
  faster here.

## Defaults on such a device

They are defaults (`Profiles::setDefault`): a profile or the game overrides
them.

- `rtx.native.pathtrace.dlssRayReconstruction` 0 and
  `rtx.native.pathtrace.upscaler` `fsr31`: the DLSS networks run without
  matrix hardware, slowly (below).
- `rtx.native.pathtrace.precompileConfigurations` 0: the other
  configurations' pipelines compile when asked for, not ahead.

## Measurements

Quadro T1000 (4 GB, driver 580.196), `remix-bench ... pathtrace grid=16
foliage=300 lights=4 window=480x270` (912x513 output on a HiDPI display),
GPU pass timers:

| | GPU frame | of which |
|---|---|---|
| DLSS Ray Reconstruction (transformer) | 116 ms | RR 81 ms, tracing 34 ms |
| NRD + DLSS Super Resolution | 68 ms | SR 26 ms, NRD 1.3 ms |
| NRD + FSR 3.1 | 40 ms | tracing 32 ms, FSR 0.7 ms |
| the same, one traversal stack | 16.5 ms | tracing 12.1 ms |

Eight meshes of 20,000 triangles re-created every frame (`grid=8 foliage=0
lights=4 churn=8 churnTris=20000 window=912x513`): the CPU geometry step took
35.9 ms building each tree again and 9.5 ms refitting them (frame 43.3 to
26.5 ms).

First compile, with neither the runtime's nor the driver's cache (`REMIX_CONFIG_DIR`
and `__GL_SHADER_DISK_CACHE_PATH` at empty directories; `pipelines.request`
in the configuration directory writes each pipeline's compile time to
`pipelines.txt`), same scene at 912x513:

| | first traced frame | slowest stages | tracing |
|---|---|---|---|
| a query site for each scene | 402 s | single-sheet transparency 398 s, indirect 165 s | 12.4 ms |
| one site for both | 185 s | single-sheet transparency about 184 s, indirect 81 s | 9.9 ms |
| and one query and one Hit site in `closest()` | 72 s | indirect and local lighting 32 s | 8.6 ms |

A month of work on the path tracer later (December 2026) the same run took
484 s: the stages had grown 1.5 to 2.5 times (the single-sheet transparency
stage alone compiled for 483 s, 0.54 million instructions once inlined, the
traversal 30 times). Timed on that stage by itself:

| module | driver compile |
|---|---|
| glslang's output, as shipped until then | 326 to 369 s |
| optimized within each function (`SOFTWARE_PASSES`) | 163 s |
| the same with debug names stripped, or returns merged | 162 s, 173 s |
| functions under 300 instructions inlined by `spirv-opt -O`, the others by the driver | 185 s |
| the same at 1000 instructions | 348 s |
| every function `DontInline` | 95 s |
| one function `DontInline` (the traversal, or one of `main`'s callees) | over 900 s |

The driver honours `DontInline`, and a frame of the bench scene then takes
110 s instead of 45 ms: no use. With `SOFTWARE_PASSES` the first traced
frame comes after 270 s (single-sheet transparency 254 s, on the critical
path by itself), and the frame takes 22 ms where it took 45 (the separate
indirect pass 12.2 ms from 32.5). With one site of the walk in `nextLayer`,
one `nextLayer` in the layers' loop and one in `secondaryHit` (0.44 million
instructions in that stage, the traversal 24 times) it came after 177 s,
and after 136 s (that stage 121 s, the frame 18.8 ms) on the tree whose
pipelines specialize paint and displacement away. What is left in that
stage twice: `cameraHit` in `primarySurface` and in `thickSheet`,
`closestGeometry` (the composition's depth and the opaque depth behind
sheets), `shadow` in the sheet's own lighting.

Six workers compile for all of that time; ten made it slower (429 s). The
lean variants added 39 minutes of compile summed over the workers after the
first traced frame (7.5 minutes of six busy cores) for the same frame time.
A stage that is small once its unused functions are dropped compiles in
0.1 to 3 s, so stripping the modules ahead (`spirv-opt` without the inliner)
would gain nothing. `closest()` was inlined seven times in the single-sheet
stage, each with three `nearest()` and three `surfaceHit()` sites, 60% of
that stage's instructions: it is now one loop with one site of each, for the
hardware stages too (one optimizes and validates as before; they were not
run, on a device without ray queries). Screenshots of the bench scene, plain,
with glass and with paint, match the stages before both changes to the
noise (mean difference under 0.1 of 255).

Tried and not kept, at the same settings: a compressed eight-wide bottom
level (TinyBVH's `BVH8_CWBVH`) traced 40% more rays in a kernel of its own
(41 against 29 million a second) but no more in the path tracer's passes
(tracing 13.1 ms against 12.1 on the small meshes above, 12.9 against 12.7
on the large ones), and refitting it took 17.8 ms where the two-child tree
takes 9.5; spatial splits (`BuildHQ`) traced no faster for two to three
times the build. Rays that stop at their first hit already run a fifth
faster than nearest-hit rays; a separate loop for them was not written.

In a game (BetaRT, Minecraft Beta 1.7.3: about 1,100 terrain section
instances; a fixed view at noon, 854x480 output, FSR 3.1), GPU pass timers,
medians of 30 frames; runs of the same build differ by up to a tenth:

| | ultra performance (284x160) | native (854x480) |
|---|---|---|
| before | frame 13.9 ms; G-buffer 2.7, stable depth 1.2 | frame 64.8 ms; wavefront trace 9.3 |
| frustum culling in the G-buffer passes | frame 11.9 ms; G-buffer 1.5, stable depth 0.7 | G-buffer 4.6 to 3.1, stable depth 1.3 to 0.8 |
| and top-level leaves split further | frame 11.1 ms | frame 59 to 62 ms; wavefront trace 8.1 to 8.5 |

- The raster G-buffer and stable depth passes drew every instance; they now
  leave out those outside the view (`REMIX_PRIMARY_FRUSTUM_CULL=0` draws all),
  on every device.
- The shader enters each instance of a top-level leaf it reaches without
  testing the instance's own box, so the builder weighs an instance as eight
  traversal steps (`topLeafCost`) and leaves hold fewer of them.
- With every query made to miss at once, the tracing passes of the smaller
  frame fell from about 6.5 to 3.5 ms: traversal is about half of them, the
  rest is shading that no traversal change reaches.

Tried there and not kept: the popped node visited in the same loop step, with
the slab test's origin term kept in the query (no difference beyond the
noise); bottom levels built with a traversal step at twice a triangle's cost
(larger leaves; wavefront trace 9.1 ms against 8.1 to 8.5).

`tests/pathtrace/software_bvh.cpp` checks the structures against direct
intersection of every triangle, with a CPU traversal written as the shader's,
through builds and refits of both levels.

## Building for such a device only

`-Dpathtrace_hardware_shaders=false` builds the ray-query stages as stubs
(each costs `spirv-opt` minutes and about 6 GB); such a build cannot trace on
a device with ray queries unless `REMIX_SOFTWARE_RAY_QUERY=1`. `-Dforward=false`
leaves the Forward+ backend out (it reports itself unsupported).

## The raster G-buffer's depth test

`gbuffer.frag` discards (alpha tests, back faces, CUT groups), so the driver
tested depth after shading and every rasterized fragment was shaded: in a
forest (BetaRT, 363 000 vertices in view, leaves over leaves) the G-buffer at
854x480 took 4.4 ms. `recordPrimary` now draws it with depth tested first
(`REMIX_PRIMARY_EARLY_DEPTH=0`: as before):

- A draw whose surface discards nowhere (`PrimaryDraw::solid`: no alpha test,
  blending, CUT group, wound, camera culling or backdrop role) uses the `SOLID`
  fragment variant, with `early_fragment_tests`. Back faces of single-sided
  surfaces are no longer its discard: `gbuffer.vert` collapses a triangle seen
  from behind (the same test, at a corner in front of the camera).
- The others first leave their depth (`PREPASS`: the same shader up to its
  last discard, no colour), then are shaded where that depth is theirs
  (`TESTED`: depth equal, not written, tested first).
- Draws keep their order in the shading stage, so the last of coplanar draws
  still shows.

The same view: 2.9 ms at 854x480 (from 4.4), 1.7 ms at 284x160 (from 2.2).

In that view at 285x160 the tracing passes are 4.7 ms of a 13.3 ms frame.
SHARC is 1.1 ms of them (0.7 ms update, 0.4 ms resolve) whatever the
resolution: the resolve walks the whole table, 0.39 ms at the default
`sharcCapacityLog2 = 22` and 0.06 ms at 18, with 21 000 entries in use.

## Translucent bodies (water) over the screen

Water filling the view (BetaRT, 854x480, lighting at 285x160) took the frame
from about 13 ms to 27.3 ms. The passes that grew: the sheet lighting pass
(5.6 ms), the single-sheet composition (4.4), the opaque pass's traced primary
surfaces (2.3, from 0.5 for the same pixels rasterized), the split local pass
(1.5 from 0.2), the wavefront start's traced surfaces (1.5) and tail (1.3).
No setting moved them (sky samples, sheet local lights, traced sheet
indirect, bounces: sheet lighting 5.35 to 4.30 ms with none).

- The composition traced four camera rays a pixel: the front sheet again for
  its body (the raster G-buffer holds no material record), the refracted ray
  behind it for the depth the body absorbs over, and two along the unbent
  centre ray for the depth of the first surface that is not a sheet. The first
  pass to walk a pixel's sheets now leaves the body and the distance behind it
  (`SheetBodies`, after the camera fog results in `frame.sheetResults`), and
  the opaque depth is the raster depth's (blended draws write none there):
  4.4 to 0.9 ms. The later walks skip the front sheet's ray with that record
  as well; that did not show in their passes' time.
- What those passes cost is not their rays. In the sheet lighting pass, with
  every shadow ray and the path off, the pass still took 4.6 ms; `direct()`
  called from `main` costs 0.3 ms, the same call inside `pathSteps`' loop
  (through `continuation`) 3 ms more, and each further inlined copy of the
  path functions in the stage, never executed, added 0.3 to 1.6 ms to the
  pass. The sheet's own light is now sampled in `main` and its paths start
  past it: 5.7 to 4.8 ms. The opaque pass's and the start kernel's traced
  variants, and the tail, are stages of that kind; the split kernels beside
  them do the same work for the same pixels in a fifth of the time.

The same view after both: 23.5 ms.

### Sheet resolve

`rtx.native.pathtrace.sheetResolve` (on; with the translucency denoiser and
raster primary visibility): the front guides pass finds, for a pixel whose
raster surface is a translucent body alone in front (water), the surface the
camera ray meets as the body bends it, and leaves it whole (`SheetBehinds`, 80
bytes a lighting pixel after `SheetBodies`). The split primary's and the
wavefront start's lean launches then light the pixel as one the G-buffer
describes; before, every such pixel was the traced launches'. The body comes
from a query no longer than the sheet's own offset (the surface's index), the
surface behind from one `cameraHit`. A surface the record cannot hold (paint,
a film, a metal colour, subsurface, another sheet, a ray portal's opening, the
sky) and other sheets (untinted, a view model's, a mirror's or a screen's
pixel, any debug view) stay the walk's.

The same view, one session: 23.9 ms off, 21.0 ms on. The traced launches go
(2.2 and 2.0 ms to 0.1 each), the lean opaque launch takes their pixels (0.07
to 0.57 ms) and the front guides pass the two queries (0.08 to 1.2 ms). The
same resolve through `primarySurface`'s own walk in that pass took 5.9 ms.
A view without water is as before (front guides 0.07 ms).
With the translucency denoiser off (DLSS-RR) the pass ends at once at a pixel
whose G-buffer surface is the sky, solid or an untinted sheet.

`primarySurface` takes the record wherever it walks the sheets, so the split
local pass, which walked them for every pixel, goes from 1.15 to 0.26 ms.

### The wavefront tail under water

A blended layer a path passes is a turn of the wavefront kernels and no
bounce. The split turns were at most `bounces`: with `bounces = 1` (this
profile) every path that met the water's surface was still going after the one
turn and went to the tail, the whole steps' loop in one kernel, 1.4 ms. With
blended geometry in the scene the split may now be one turn more
(`wavefrontBounces` still bounds it): the tail is empty there, and the frame
17.8 ms (from 20.8). The pass table lists a kernel once however many turns it
ran: compare the frame's time.

### Sheet path queue

`rtx.native.pathtrace.sheetPathQueue` (on; with the wavefront indirect pass,
a denoiser and raster primary visibility): a front sheet's path runs through
the wavefront kernels, in a turn of their own after the opaque pass (which has
read the frame's own turn by then) and before the sheet lighting pass. The
start kernel starts it where the pixel has one sheet, as the G-buffer holds
it, PBR (water's reflection), with one sample a pixel; the finish kernel
leaves its radiance in the sheet's result (`packSheetPath`), and the sheet
lighting pass, pushed the same bit (`featureSheetRound`), adds the sheet's own
light to it and traces nothing. Start and finish launch over the sheet tiles.
Other sheets (layered, painted, filmed, measured, additive in front, on a
screen, non-PBR) are the sheet lighting pass's own as before. A path's hit
does not take the opaque surfaces' denoised light where it is on screen
(`translucentRadiance`, the sheet lighting stage's alone).

The same view, one session: 20.2 ms off, 17.5 ms on. The sheet lighting pass
goes from 3.8 to 0.45 ms, and the turn is 1.6 ms (start 0.15, trace 0.33,
shade 0.99, shadows 0.07, finish 0.06). Twelve screenshots averaged differ by
0.0006 on average (0.056 at most), and the deviation over time is the same
(0.0020). Without a sheet in view the turn's launches are empty (0.002 ms
each).
