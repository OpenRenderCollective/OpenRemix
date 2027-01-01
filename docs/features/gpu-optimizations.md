# Ray-tracing GPU optimizations

The Performance tab's **GPU optimizations** panel holds path-tracing options
that do not change what is rendered. Opacity micromaps need an optional Vulkan
extension and are greyed out without it.

## Opacity micromaps

`rtx.native.pathtrace.opacityMicromaps` (0/1, default 0) and
`rtx.native.pathtrace.opacityMicromapLevel` (1-8, default 8) attach
`VK_EXT_opacity_micromap` data to alpha-tested geometry. Traversal settles
micro-triangles that are always opaque or always cut out; only the rest reach
the shader's alpha test (`acceptCandidate`). The device needs
`VK_EXT_opacity_micromap` and `VK_KHR_synchronization2`
(`runtime/device.cpp`); Metal has no equivalent.

- **Proof, not approximation.** `scene::OpacityCache` already proves whole
  triangles opaque from the CPU texture copy, the alpha combiner, vertex alpha,
  tint and the compare function, with filtering, wrapping and rounding margins.
  `OpacityCache::bakeMicromap` applies the same interval proof to each
  micro-triangle's texel footprint, and also proves "always fails" from the
  footprint's alpha range (a min/max pyramid of mip 0). Anything unproved is
  stored as unknown-opaque, so the shader still decides it. Textures kept
  block-compressed ("Keep BC textures compressed") have no decoded copy:
  `compressTexture` records each mip-0 4x4 block's alpha range instead
  (`CompressedPixels::alphaBlocks`, widened by one step for hardware decoding
  differences), and the pyramid starts at block cells. Dynamic textures and
  moving texture coordinates prove nothing from texels.
- **Eligible surfaces** are those the opaque-triangle split already handles:
  double-sided (or one-sided with hardware face culling), not blended, no
  transmission, compare LESS/LEQUAL/GREATER/GEQUAL. Decals are excluded because
  visibility rays skip them before the alpha test.
- **Subdivision** is chosen per triangle from its texel area (about two
  micro-triangles per texel, since every footprint is widened by half a texel
  of filtering; up to the level setting and the device limit). Proved
  regions stop subdividing early; uniform triangles use the special indices and
  store no data; identical micro-triangle arrays are shared. A partition with
  nothing proved gets no micromap.
- **Identity.** A micromap belongs to its immutable opacity partition and is
  part of the cache key (the level) and of the texture check: a replaced texture
  always proves it again. Mesh view keys and the BLAS input content include its
  hash and indices, so the geometry cache, refits and texture replacement never
  reuse a stale one. A refit keeps its BLAS's micromap; a changed micromap
  rebuilds the BLAS.
- **GPU objects** (`pathtrace/geometry.cpp`, `pathtrace/blas.cpp`). Each BLAS
  has one micromap holding its surfaces' micro-triangles; every non-opaque
  geometry points at it with an index per triangle, stored in the BLAS input.
  Micromaps are built in the same command buffer just before the BLAS builds,
  and every acceleration structure built with one keeps it alive (including
  compacted copies).
- **Order.** `scene::microTriangleIndex` is the specification's hierarchical
  ("bird curve") order. `remix-micromap-test` checks it against anchors
  measured on an RTX 5080 with `tools/vulkan-probes/shaders/micromap.comp`
  (the probe tool has no host mode for it yet).

- **Level.** Foliage cards span many texels per triangle, so low levels leave
  most micro-triangles straddling a cutout edge. On `ep2_outland_06a`'s forest
  (Garry's Mod, RTX 5080) level 4 left 76% of micro-triangles unknown and level
  8 34%, which removed 66% of the shader alpha tests; level 8 added no
  measurable VRAM. Hence the default of 8.
- **Background baking.** The triangle partition is proved on the frame path
  as before, but the tracer bakes micromaps on two background threads
  (`OpacityCache::setAsyncMicromaps`): `partition()` returns the partition at
  once, marked `micromapPending` and traced with the shader's alpha test, and
  `collectMicromaps()` (start of `prepareScene`) installs finished bakes as
  replacement partitions. Frame draws find them on their next lookup; units of
  the persistent static set holding a pending partition take the replacement
  and are rebuilt (`StaticScene::sync`), so their BLAS gets the micromap a few
  frames later. A level change drops queued bakes (an epoch); a pending entry
  whose bake was dropped counts as a miss for `find()` and is queued again by
  `partition()`. At level 8 the forest bakes in about 7 s without lowering the
  frame rate, where the synchronous bake stalled the game for about 3 s.
  `REMIX_SYNC_MICROMAPS` bakes within the frame (the GPU micromap test).
- **Content reuse.** Bakes are also keyed by surface content (indices, texture
  coordinates, vertex alpha) with the cache key and partition. A mesh uploaded
  again with new positions only (swaying foliage, every frame) takes the
  micromap of an earlier copy, or waits for its bake in flight, instead of
  baking again: in the background, a bake per copy never caught up with the
  next copy.

Baking runs on the CPU when a surface's partition is first proved, so enabling
micromaps (or a new alpha-tested mesh) costs one proof per surface. Changing
either setting proves the kept static set again. `REMIX_OPACITY_DIAGNOSTICS`
prints the frame's micromap counts (micro-triangles opaque, transparent and
unknown) and the bakes queued and installed so far.

One difference from the shader-only path: subsurface probe rays
(`subsurface.glsl`) count every surface crossing without an alpha test, so a
cut-out micro-triangle is no longer counted there.

`rtx.native.pathtrace.shadowMicromap2State` (0-2, default 2) lets shadow-type
rays (sun, sky and local light visibility) skip the shader's alpha test on
micromapped geometry altogether: the bake stores each unproved micro-triangle
as unknown-opaque or unknown-transparent by the alpha estimated at its centre,
and these rays force the two-state reading of the micromap. 1 applies it to
the indirect pass, the radiance cache and every sky ray; 2 also to the primary
surface's sun and local light shadows. Camera and bounce rays keep the exact
test. A cutout's shadow edge then follows the micro-triangles (about half a
texel at the level the triangle got) instead of the texels. Geometry without
a micromap (paint, wounded instances, moving texture coordinates, dynamic
textures, anything the bake proved nothing about) is traced as before. On
`ep2_outland_06a`'s forest (Garry's Mod, RTX 5080, 960x540, level 8) the GPU
frame took 8.03 ms exact, 7.64 ms with 1 and 7.21 ms with 2, images within
run-to-run noise; 0 restores the exact shadow test. Compressed textures with
alpha keep a quarter byte per texel of CPU memory for the estimate.

## Wavefront indirect lighting

`rtx.native.pathtrace.wavefrontIndirect` (0/1, default 0) runs the separate
indirect pass (one sample a pixel, denoised lighting) as small kernels
(`pathtrace.comp`, `WAVEFRONT_PASS`) instead of one kernel that carries a
whole path. Each compiles alone, with fewer registers than the whole path
needs, and the bounce kernels launch only for the paths still going:

- **start** (over the screen): the primary surface, the first direction and
  the sky rays' directions and weights; a pixel without a path (sky,
  blended) gets its result here.
- **sky**: the sky rays' shadow rays (and sky-guide training) over the paths
  that have them.
- per split bounce (`rtx.native.pathtrace.wavefrontBounces`, 1-16, default
  2): **arguments** (one invocation: the indirect dispatch over the bounce's
  list of live paths), **trace** (the bounce ray's receiver query, and
  whether paint lies before the receiver) and **shade** (that bounce,
  appending the paths that go on to the next list): the paths with paint in
  front of their receiver in a kernel that peels it, the rest in one with the
  paint peel compiled out (`shade painted`, `shade unpainted`). A shade
  kernel stops at a blended layer; the next trace kernel or the tail takes
  the layer behind it.
- **tail**: the remaining bounces of the paths left, in one kernel (a kernel
  per bounce of the long roulette tail costs more in launches than its few
  paths do).
- **finish** (over the screen): the denoiser inputs and the opaque pass's
  transport, as the single kernel writes them.

`rtx.native.pathtrace.wavefrontShadowQueue` (0/1, default 1) moves the split
bounces' sun, sky and local light shadow rays into a **shadow** kernel over
their own list (the local light's sample is still drawn in the shade kernel).

The path state between kernels (origin, direction, throughput, radiance and
random state exact, the rest as halves) is in per-pixel records, allocated
while the option is on: 220 bytes a pixel, plus 16 a sky sample or 48 with
the shadow queue, whichever is more (268 by default: 133 MiB at 960x540,
942 MiB at 2560x1440). Neither the receiver query nor the alpha test draws
random numbers, so a path continues as the single kernel's would; images
match within noise. The kernels compile with the temporal lighting passes, or
in the background when the option is turned on later; until all have, the
single kernel runs. GPU timings name them `Trace indirect (wavefront ...)`.
On `ep2_outland_06a`'s forest (Garry's Mod, RTX 5080, 960x540 render, paint)
the indirect pass took 3.30 ms as one kernel and 2.18 ms as wavefront
kernels with the shadow queue (frame 8.28 to 7.33 ms).

`rtx.native.pathtrace.wavefrontLocalQueue` (0/1, default 1, with the shadow
queue) moves the split bounces' local light samples into a **local lights**
kernel as well: a deferring shade kernel stores its vertex (112 bytes a
pixel: the point, random state and throughput exact, the normals octahedral,
the material as halves) and the kernel, run over the shadow queue's items
before the shadow kernel, draws the sample, writes its shadow ray into the
vertex's item and redoes the path's motion weight with the light. The shade
kernels compile without the light sampler: the unpainted one takes 168
registers instead of 229 to 235 in scenes without subsurface materials (230
with them; the painted one's peak is the paint peel), the local kernel 96.
Same image within noise. On `cp_brew` (as below) the unpainted shade kernel
took 0.48 ms instead of 0.51 and the local kernel 0.06 ms. Until the queue's
variants have compiled the shade kernels sample themselves.

`rtx.native.pathtrace.wavefrontPeelQueue` (0/1, default 1) gives the painted
shade kernel's paint peel a kernel of its own, run over the painted list
between the trace and shade kernels: it runs the peel (`closest()`) for each
painted path and stores what it leaves the receiver (48 bytes a pixel, as
halves): nothing, the sums to compose on it, or, where the first layer shows
as an ordinary surface, that layer in the receiver's place. The painted shade
kernel composes from the record after its receiver is built, without the
peel's queries or the paint's material: with the local light queue it takes
168 registers instead of 243 to 247 (224 to 230 without that queue); the peel
kernel takes 168. Same image within noise. On `cp_brew` the painted shade
kernel took 0.11 ms instead of 0.13 and the peel kernel 0.08 ms.

A deferred local light sample's light guide observation (`trainLightGuide`)
is made by the shadow kernel, once the sample's visibility is known (a record
of 16 bytes a pixel). Made when the sample is drawn, it counted every such
sample as blocked, and the primary pass, which reads the same cells, guided
towards lights it took for occluded: on `gm_brmovie_complete` (11,000 local
lights, 2560x1440) its local lighting took 8 to 10 ms instead of 4.

`wavefrontBounces` defaults to 2 because the tail kernel (the remaining
bounces in one kernel, 255 registers) is slow for what it does: on `cp_brew`
it took 0.39 ms for everything after the first bounce, where the split
kernels take about 0.1 ms for the second bounce and leave the tail 0.015 ms.
Past the second bounce almost no paths are left (Russian roulette), so more
split bounces add dispatches without work.

## Split primary surface

`rtx.native.pathtrace.splitPrimary` (0/1, default 1) runs the denoised opaque
lighting pass as two launches over the screen (`pathtrace.comp`
`primaryRole`, a specialization of the opaque pipeline's own variant), and
a third over a list:

- **producer**: every pixel's raster surface and, where the raster G-buffer
  alone describes it, its local light (after the subsurface draw, as the
  one launch takes it), stored with the random state it leaves (48 bytes a
  pixel). A pixel whose surface needs a traced camera ray or the sheet walk
  (decals, films, subsurface records, sheets: the start kernel's conditions)
  it lists and marks done.
- **listed pixels**: the one launch's pipeline over the producer's list
  (`primaryListLaunch`, an indirect launch), each pixel shaded whole as the
  producer used to. The producer then holds neither the traced fallbacks
  nor the second copy of the light sampler they inlined: on
  `ep2_outland_01a` its code was about 96k instructions, and a GPU Trace
  showed 18% of its warps' samples waiting on instruction fetch.
- **consumer**: the other pixels, the surface read from the G-buffer and the
  local light from the producer; sun, guides and stores as before.

The wavefront start kernel splits the same way, without a buffer: both of
its launches tell from the G-buffer whose a pixel is. The launch for
G-buffer surfaces takes 123 registers where the start kernel took 236 to
244; the one for traced surfaces runs the full kernel over its few pixels
(0.05 ms on `cp_brew`, the other 0.31 ms where the one launch took 0.30).

The consumer holds neither the surface fallbacks (`cameraHit`, the material
record) nor the light sampler: 168 registers where the opaque pass takes the
255 maximum (8 to 12 warps an SM on NVIDIA). Same image within noise. Until
both launches have compiled, and with sparse rendering, the single launch
runs. On `cp_brew` (Garry's Mod, RTX 5080, 1280x720 render) the two take
1.08 + 0.26 ms where the one took 1.20 ms; the frame is unchanged within run
noise.

## The static list

With `rtx.native.scene.persistentStatic` the surfaces of static instances lie
in front of the surface table and stay there from frame to frame
(`pathtrace/frame_tables.h`). A change costs what changed:

- Every instance has a place (`pathtrace/static_places.h`). Places rise in
  trace order, because the shaders walk layers at one distance in the order of
  their surface numbers. The table has a free entry for every one used (two in
  a small one), spread through it: a new stretch of a world brings thousands of
  surfaces within a few frames. A new instance takes free entries between its neighbours;
  where there are none, the neighbours up to the nearest ones move. One that
  goes leaves its entries free (all zero; no instance points at them).
- When half of that room is used up, the table becomes longer and the free
  entries are spread through it again a part a frame (`places::Sweep`), about
  2048 surfaces or three times what came in. When most surfaces are gone, the
  table becomes shorter in the same way.
- Materials keep their texture slots while an instance uses them, and share
  the slots of their maps. A slot without a user is free for the next material
  and shows the default texture until then.
- A log of changed ranges says what each frame slot's copy on the card lacks.
  Only that is written, compared and copied, and only changed texture slots
  are looked up again.
- What SHARC and the scene's signature compare of the static instances is a
  sum of one hash for each, not all their bytes.
- A compacted structure changes one address in the list.
- The worker threads write the surfaces of changed instances and look up their
  last positions. What removed instances held is freed over the next frames.

A scene instance that is hidden stays in the list: a host with a visible set of
its own hides one part of a world and shows another at every camera cut, and
back again at the next. The hidden instance keeps its place, its surfaces, its
texture slots and its records. It is in no acceleration structure over the
instances, does not light, and is in none of the sums, flags, counts and draw
lists, so that the frame is the one it would be without it. Hiding or showing
one changes its mark and those sums: nothing is made, moved, written or copied
to the card.

- One changed while hidden is made again, hidden. Shown again, an instance is a
  static one that stood there: its motion is zero from its first frame on, where
  a list made from scratch would have no last position for that one frame.
- A hidden one gives way at once to anything drawn under its identity.
- It is given up after 3600 frames without being drawn, or when more than 32,768
  hidden draws are kept, the longest hidden first, at most 512 a frame. All of
  them go when texture slots run out and when a frame is traced without the set.
- Each costs 576 bytes a surface in the table of every frame slot, and as much
  in the free entries that go with it. Its mesh and textures stay on the card.

A history reset (a camera cut) changes nothing in the list. No shader uses a
surface's last position in such a frame, so the instances that stand still keep
theirs, and the table is not written for it.

The list's next size is known long before it is reached (`places::ahead`: a
third more, and 8192). `FrameTables::makeRoom` makes and touches the memory for
it on another thread and moves the list there when it is ready. The card's table
still grows when it is full, in the frame that needs it.

The moving surfaces follow the list and are written every frame, by the
workers. Their materials keep their texture slots as long as the same ones come
in the same order; from the first that differs on they are numbered anew.

All is laid out again when texture slots run out, when the static set was not
drawn for a frame and after a frame that was given up halfway. When more than
4096 surfaces would have to move for one spot, all move, in place.

What still goes through the whole list after a change, though only through
small records: the order of the instances and of the draws from the first
change on, and the static acceleration structure over the instances, which the
card builds anew. Metal and runs with geometry digests lay all out at each
change, as before.

`persistentStaticValidation` checks every place, slot and sum against tables
written from scratch.

## Scene instances that stand still

Scene instances (`remixapi_AddSceneInstancesEXT`) cost processor time for what
changed, not for how many there are. With `rtx.native.scene.persistentStatic`
(on by default) each is looked at until it draws what it drew before. From then
on a replay counts it without looking at it, and a named event brings it back:
moved, shown, hidden or described anew, a mesh or material of it made anew or
destroyed, or another set of mods. All are looked at again when the setting is
off, when a frame draws them a second time or relative to an origin, and when
they could pass 65,536 draws (`scene/retained.cpp`).

`rtx.native.scene.persistentStaticValidation` also compares each replay with a
look at all of them. What differs goes to the error output ("Scene instances: a
replay differs from a walk of all of them: ..."), and the frame statistics count
it ("# scene instances looked at ..., of them wrong ..."; 0 is right). It costs
what it saves: for tests only.

## Tests

- `remix-micromap-test`: hardware-measured order anchors, table nesting, and a
  brute-force check that every point of an opaque (transparent) micro-triangle
  passes (fails) the shader's alpha model.
- `remix-opacity-micromap-test` (GPU): identical images with micromaps off, on
  and off again, for ray-traced primary visibility, sun shadows and a refitted
  skinned mesh, and fewer shader alpha tests in the ray profile.
- `remix-shader-execution-reordering-test` (GPU): the SER pass runs and matches
  compute within rounding; `REMIX_TEST_SER_BENCHMARK=1` prints 1080p timings,
  and `REMIX_TEST_SER_MATERIALS=legacy|pbr|mixed` selects the material classes
  (legacy and PBR are the only classes with different shading code, so a mixed
  scene costing no more than the pure ones means there is no divergence for
  per-class hit shaders to remove).
  `REMIX_PATH_FIXED_SEED` makes every frame draw the same samples.


### Scene-dependent temporal preparation

Path tracing treats emissive-source eligibility as a prepared resource contract alongside perspective
and local-light eligibility. Source discovery is sticky for the enabled backend; the requested key
includes its split-lighting requirement. Candidate initialization and required pipeline compilation
run on the existing preparation workers, and activation retains the existing queue-idle/retirement
boundary. The active tracer uses its immutable prepared emissive hint, keeping combined lighting
while a split-layout replacement is pending. Temporary emitter visibility changes can still request
lazy sampler variants, but do not rebuild temporal targets. Genuine preparation failures retain the
existing diagnostics/fallback behavior; NOT_READY is not globally suppressed.
