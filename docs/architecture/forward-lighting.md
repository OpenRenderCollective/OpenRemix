# Forward material and lighting architecture

## Direction

Forward+ is the rendering framework, not a lighting technique. Its default preset
is named **Source 2**: baked static direct lighting and diffuse irradiance on
surface lightmaps, volume probes for moving receivers, and parallax-corrected
cubemap reflections. Dynamic casters modify baked lighting through mixed shadows.
Opaque materials sample parallax cubemaps directly when cubemaps are the only
reflection source. Conservative per-draw masks limit the probe search. Optional
SSR and ray reflections use the fullscreen resolve, as do cubemap fallbacks
with live diffuse GI. SSR is off by default. MSAA is the default antialiasing
method.

Material authors should initialize a surface, change its properties and call one
standard shading entry point. Material evaluation must not know the lightmap
layout, probe lookup, shadow atlas, cluster format or reflection source. Source
engine classification and entity/light-style translation stay in the adapter.

The s&box reference is `Material::Init` followed by
`ShadingModelStandard::Shade`, with direct and indirect terms combined internally.
Our GLSL interface should offer that simplicity using ordinary structs/functions;
matching syntax does not require migrating shader languages or exposing GPU ABI.

## Contracts

- **Surface:** linear albedo, emission, roughness, metalness, opacity and shading
  normal. Keep sampled material values separate from packed GPU material records.
- **Receiver:** position, geometric normal, view direction, coverage, receiver
  classification and optional baked coordinates/identity. Viewmodels change camera
  and shadow policy, not the meaning of lighting or material properties.
- **Lighting:** separate diffuse irradiance, direct/specular response and reflected
  radiance. Document irradiance versus irradiance/pi at each boundary. Apply albedo,
  BRDF, exposure and display conversion exactly once at their respective stages.
- **Visibility:** attributed static visibility and dynamic occlusion are distinct.
  Baked lights must not silently return to static-world shadow rendering.
- **Reflection transport:** scene-linear radiance and confidence, before receiver
  BRDF. SSR composes once with the selected fallback; normalize captured lighting
  against receiver irradiance before that composition.

Reflection reconstruction is selected when its target is created. At native
resolution, source radiance/confidence already aligns with the receiver texel;
the filter kernel fetches it directly. Reduced-resolution sources retain the
2x2 bilateral reconstruction. Changing reflection scale recreates the target
and its specialized kernel; this does not add a lighting technique or runtime
material branch.

Initial extraction: `shaders/receiver-lighting.glsl` owns diffuse receiver lookup
for world and viewmodels. It preserves the existing surface/probe/live-GI behavior
and aggregate-light bookkeeping.

`shaders/surface-values.glsl` defines resource-free evaluated values and
`initSurface` defaults; `shaders/surface.glsl` holds the standard PBR decoder. It separates material sampling, emission, normal mapping and roughness
filtering from receiver lighting. The packed `Material` record remains an internal
compatibility input; it is not the shader authoring contract.

The standard surface decoder applies normal-derivative specular antialiasing:
it adds bounded screen-space normal variance to squared material roughness.
This suppresses highlights narrower than the pixel footprint; it is not a
fixed distance fade. SSR selects a colour mip using perceptual roughness,
receiver-to-hit pixel separation and grazing-angle stretch
(`shaders/radiance-filter.glsl`). Parallax cubemaps start with a roughness
level in the GGX-prefiltered chain (`shaders/probes.glsl`). When the receiver
is closer to the projected hit than the capture is, each halving of that
distance ratio sharpens the reflection by one mip before clamping. The
correction fades with squared roughness. Misses, degenerate projections and
fully rough surfaces retain the original level. Each probe in a blend uses
its own capture position and proxy.

`shadeSurface(Surface, ShadingReceiver)` is the selected world/viewmodel model
entry point. `shading-model.glsl` binds the default to `shadeStandardSurface` at
compile time. Alternate models replace that module rather than editing the pass.
Standard direct-light composition is imported by the standard model; the water
model imports its own standard local-response adapter. `ShadingResult` contains scene-linear colour and reflection guides;
pass adapters retain coverage/depth policy and output attachment writes. Baked
receiver coordinates, chart bounds and light identities are explicit inputs to
local-light evaluation, shared with the specialized water path. These are internal
contracts, not a stable public shader ABI. The implemented providers have separate
publication/cache ownership; runtime material program loading remains pending.

Reflection normalization uses the existing RGBA16F guide: octahedral world normal
in XY, roughness in Z, receiver irradiance/pi luminance in W. Negative roughness
marks invalid geometry; negative luminance marks unavailable lighting; zero
luminance is known darkness. All consumers use `reflection-guide.glsl` to decode
the normal. The same covered MSAA sample supplies normal, roughness, irradiance,
F0 and depth. Metal-only shading still evaluates incident irradiance for this
purpose. The earlier separate R16F/R32F irradiance targets and fifth storage-image
write have been removed. Scene quality and performance qualification still precede
playable deployment; compact storage alone does not establish a frame-time gain.

World, viewmodel and water cubemap fallback now share lighting normalization.
Capture reference luminance follows the same spatial, priority and feather weights
as radiance; explicit assignments use their selected layer's reference. Correction
is applied before SSR composition. Unknown receiver lighting and nonpositive
capture references remain neutral; known black can suppress reflection energy.
The initial gain ceiling is one, matching VRF's modern non-VR profile. This does
not implement every Source 2 lighting profile or its rough nonmetal lightmap-SH
reflection transition. Severe HDR haze remains an open visual diagnosis.

## Opt-in material shader overrides

Lighting presets select techniques. Material shader selection is independent:
the adapter may map a game's shader identity to an optional material implementation.
Unmapped materials keep standard PBR conversion, AutoPBR and Remix replacements.
Source shader names and VMT interpretation belong in the GMod adapter, not native
renderer dispatch. Exact Source material compatibility is optional and must not
implicitly replace the selected lighting providers.

A future single-file authoring format can declare parameters, textures, stage code,
supported passes and named resource requirements. Scene colour/depth requirements
must participate in pass planning; shaders must not rely on internal descriptor
numbers or access arbitrary renderer resources. Depth, alpha coverage, shadow,
MSAA and viewmodel behavior need explicit contracts and sensible fallbacks.

Evaluate HLSL/Slang compiler integration separately from the file format. Do not
migrate all shaders or expose a new public ABI just to resemble `.shader`/`.vfx`
syntax. Start with the standard Surface and shading interface, then prove the
override path with a Refract material before broad compatibility work. Envmap masks
can control reflection response while reflection radiance still comes from the
chosen provider. Capability validation, resource ownership and cached variant
identity must be part of the design before accepting adapter-supplied programs.

## Modules and presets

The private `shadows::SunMaps` owner retains the world sun image, per-layer views
and framebuffers, and frozen-projection cache. The renderer borrows its targets
for enabled-cascade draws; this boundary adds no per-draw callback
or shader dispatch. Local shadows and world sun maps borrow the same compatible
depth render pass. Retire those resource owners before destroying that pass,
after the renderer's outstanding fences have completed. Viewmodel sunlight keeps
its separate close-up owner and uses the world image only as its existing fallback.
Sun layers are initialized and neutralized on enable/source transitions. Unchanged
disabled sunlight reuses those valid neutral images instead of clearing moving
layers every frame. Re-enabling sunlight refreshes all cascades. The diagnostic
`movingSunUpdates` counts actual moving-layer render passes, including clears.
The diagnostic `movingSunDraws` array counts submitted world geometry calls per
cascade. `rendering.liveCasters` instead counts non-captured world commands,
not distinct actors or visible props. An unarmed camera need not have empty
moving shadow maps; establish conservative admission before bypassing queries.

Resolve configuration into an immutable per-frame lighting plan on the CPU. A
preset supplies defaults; explicit component overrides produce a Custom selection.
Keep quality parameters independent of technique selection. Preserve existing
configuration keys through deliberate migration rather than resetting user files.

Independent services are static direct lighting, diffuse irradiance, reflection
fallback, screen-space reflection transport and dynamic visibility. Modules declare
the services they provide, required geometry/resources, update policy and supported
receiver types. A unified solution can provide multiple services with shared state;
it must replace those services together without duplicate baked/analytic energy.
Unsupported combinations need explicit diagnostics and documented fallback.

Do not implement per-pixel virtual dispatch or a generic runtime shader plugin
system. Select bounded shader variants and passes from the resolved plan, allocate
only required resources, and retain existing fenced publication/lifetime rules.
Providers should own bake/cache invalidation and their GPU resources. Material
changes and viewmodel changes must not invalidate unrelated static lighting.

Initial CPU integration: `lighting_plan.h` resolves existing baked/live-GI energy
ownership and mixed-light selection without mutating requested quality or custom
bake settings. The bake recorder and frame setup consume the same resolved plan.
Frame setup snapshots its receiver/highlight policy before light enumeration;
per-light response preparation does not reinterpret saved options. Capture
configuration remains independently resolved for reflection transport. `presets::source2()` now constructs the
runtime default profile under the name Source 2, preserving its previous values.

The combined baked path shortlists optional analytic highlights per lightmap block.
The bake worker prepares coverage from existing bake data, and the frame worker
ranks the settled light selection. Mixed-shadow owners retain their full response.
With up to 32 runtime lights, the chart mask intersects the cluster membership
mask so the shader visits surviving lights in their original order. Larger
runtime lists use the ordinary cluster enumeration with captured highlight IDs.
Unknown coverage, changing lightstyles and incompatible receivers use the full
light list. `REMIX_DEBUG_CHART_HIGHLIGHTS=0` disables the shortlist for comparisons.

Typed technique selection now lives in `techniques.h`: static direct lighting,
diffuse transport, reflection fallback, SSR and dynamic shadow requests are separate
fields. The default preset and UI use this shared selection layer. The F12 Rendering panel now offers Source 2
selection and derives Custom from individual technique changes. Selecting Source 2
preserves quality, display, cache and authored-volume preferences. Existing component
keys remain the persisted representation; no separate preset state can contradict
them. A disabled zero cubemap budget is restored to the default positive budget
when the preset enables cubemaps. Existing supported technique combinations can
be selected without exposing storage details to materials. This is not a generic
provider registry. The Source 2 recipe shares transport admission between diffuse
baking and automatic captures; the controller still coordinates their finishing.
Reflection images, placement admission, cache providers and shader sampling have
separate owners and contracts. Live or disabled diffuse uses the standalone
capture lifecycle instead. Capture enable follows the cubemap budget independently
of diffuse enable, so disabling surface/probe baking does not disable cubemaps.
The shared recipe keeps ordered finishing and conservative reference admission
explicit. New component recipes must declare their own compatible reference domain.

Preset application preserves model lightmap chart eligibility as a receiver-coverage
preference. The default profile enables it, but manual-density configurations may
disable it because model charts require budget fitting. Technique selection must
not silently change that quality policy or enable an unsupported combination.

**Dynamic** (`presets::applyDynamic`) is the second preset and bakes nothing: analytic
direct lighting with shadow maps, Split Radiance Cascades diffuse and ray reflections
over screen traces. It is derived from the same component keys as Source 2. Its diffuse
and reflections need ray queries; the resolved plan applies the per-technique fallbacks
without them, which returns the diffuse request to the baked field. Local shadows
remain bounded by `shadows::maximumLights`, which this preset exposes because no light
is baked. It is not a default and has no scene or performance qualification yet.

### Split Radiance Cascades

`Diffuse::SplitCascades` (`ray/cascades.h`, `ray/cascade_shaders/`) implements Freeman,
Sannikov and Pitt-Francis, "Split Radiance Cascades: Real-Time Global Illumination via
Sparse Radiance Probes". It is a live diffuse source like ray-query GI and reuses that
receiver boundary: world and viewmodel shaders compile `diffuse-cascades.glsl` through
`receiver-lighting.glsl`, and the draw loops bind its probes as set 2 where the
ray-query variant binds the ray scene. It traces in compute, so it needs ray queries
but not fragment ray queries.

One build per frame, recorded after every pass that reads the previous one:

1. **Insert.** Each sampled pixel of the resolved depth and normal guides inserts its
   nearest probe of all four cascades into one spatial hash. Probe spacing doubles
   per cascade and per level of detail; the level follows the Chebyshev distance to
   the camera so probes keep their size on screen, and adjacent levels overlap and blend.
2. **Launch and trace.** One ray per sampled pixel goes through the live scene's
   transport batches (`bake::Transport::recordDeviceRadiance`), which returns radiance
   and hit distance. Directions follow the R2 sequence along the Morton order of the
   ray grid, an approximation of the paper's per-probe prefix sums.
3. **Deposit (ray splitting).** A ray is occluded in the cascade whose interval holds
   its hit and passes through every cascade below; cascades above are untouched.
   The last interval has no far end and takes the environment on a miss.
4. **Merge.** From the farthest cascade down, each direction adds the transmitted part
   of the cascade above, interpolated over the existing neighbours (sparse trilinear).
5. **Irradiance.** Cascade 0 is convolved into a 6x6 octahedral tile per probe, which
   receivers sample with sparse trilinear weights.

Departures from the paper, and current limits:

- Receivers read the build of the previous frame, because the build needs the frame's
  completed guides. A receiver no probe covers yet (a disocclusion, the frame after a
  cut) keeps the flat ambient term for that frame.
- Every build traces from empty bins. Temporal accumulation blends each probe's
  irradiance tile with the same probe of the previous build (up to 16 builds), found
  by key in the previous table, and shifts the ray pattern each build. A cell that
  changes level of detail starts again. There is no multibounce cache; further
  bounces come from the transport's path bounces instead.
- A direction no ray reached takes the cascade above unchanged. The paper relies on
  its sampling to fill every used direction.
- Water keeps its ordinary path and does not read the cascades. Viewmodels read them
  where world probes happen to surround the model, and ambient otherwise.
- Reflection batches and cascade batches share the transport's per-submission
  constants: with hardware reflections enabled the cascades use the reflection bounce
  count. Cascade rays are not range limited (a ray cut short reads as a miss and
  would bring the environment into any room larger than the range), so the shared
  scene traces to 10 km and reflection batches reject hits beyond their own range.
- Probe pools are fixed (32768, 8192, 2048 and 1024 probes for cascades 0 to 3),
  shared by every level of detail, and use roughly 135 MiB with the two irradiance
  atlases. Probes beyond a pool are dropped for that build, which darkens whole cells,
  so the build reads its probe counts back and lowers the probe density until they
  fit. The status line reports each pool's use.
- Pixel tests cover a lit, an occluded and an emissive case in a small fixture. Scene
  quality, noise without accumulation, and frame cost in a real map are unqualified.

Candidate future providers include DDGI, distance-field or
volume-based reflections and virtual shadow maps. They are design targets, not
implemented options or promises of interchangeable quality. Their directional,
visibility, temporal and specular limits must be measured before presets use them.

## Migration sequence

1. Extract current receiver lighting without changing images. Establish material,
   receiver and lighting result contracts; migrate standard world and viewmodel
   shading to one entry point. Keep specialized water/coverage paths explicit.
2. Extract baked direct, diffuse surface/probe and reflection implementations behind
   those contracts. Finish cubemap normalization with actual surface irradiance.
3. Introduce the resolved lighting plan and Source 2 preset in settings and UI.
   Migrate existing settings, preserve overrides, and test cache/resource transitions.
4. Inventory experimental flags, debug environment switches, duplicated paths and
   stale aliases. Classify each as supported, diagnostic, pending evidence or retired.
   Remove retired implementations and callers together; do not delete working
   fallbacks or historical evidence merely because they are old.
5. Profile CPU submission, shader execution, overdraw, light lists and reflection
   work independently. Extend aggregation only where measured: depth batching is
   already supported, colour batching needs material/visibility/receiver correctness.
   Avoid claiming fewer source draws means a proportional frame-time improvement.
6. Add alternative providers only after the default path is verified and the first
   real alternative proves the contracts useful. Keep quality issues and the existing
   roadmap active throughout the migration.

## Acceptance

Behavior-preserving steps require shader compilation across world, viewmodel,
live GI, water, MSAA and depth variants, plus relevant GPU readbacks.
Use frozen scene comparisons before deployment and measure performance separately.
Preset switching must preserve styled-light behavior, dynamic shadows, authored
cubemaps, cache reuse and frame-slot ownership. No public Remix ABI changes are
required. Reference VRF for Source 2 lighting behavior and s&box for shader authoring
structure; distinguish their observed behavior from claims about native CS2.

Known quality issues remain: HDR/reflection haze, rough prop probe interpolation,
Construct lightmap artifacts, outdoor cubemap coverage, and bake/runtime cost.
Architecture work does not mark those fixed. Detailed tasks remain in the
[Forward+ roadmap](../features/forward-plus-roadmap.md).

## Settings inventory and compatibility

`lighting_plan.h` resolves ownership behind the saved `bakedLighting`,
`selectedBakedLights`, `aggregateDiffuse`, `fullyBakedLights`,
`bakedGeometryLights` and `groupedStyledDirect` requests. Some retain historical
experimental names even though runtime baked mode derives related policy. The
[control catalog](../features/forward-plus-controls.md) records the reviewed
Forward+ keys, aliases, developer overrides and private candidates. Shared native
and adapter controls remain outside that inventory. Live GI ownership is
resolved centrally; callers must not create a second policy through independent
booleans. A historical name does not establish that a supported fallback is unused.

The rough-metal fixture exposed fallback cubemap coverage holes: subdivision
created more cells than valid capture sites, then discarded empty cells. Fallback
placement now splits populated site sets, retaining coverage with sparse origins.
This concerns scenes without a closed spatial partition; fitted BSP coverage and
Construct's outdoor gaps remain separate quality work.

## Irradiance encoding as a provider boundary

The current surface path stores full nine-coefficient SH and performs up to four
filtered atlas fetches per coefficient with bicubic reconstruction. Exactly-zero
basis terms skip their fetches; no SH bands or weak nonzero terms are discarded.

The opt-in compact surface path follows the RGB directional profile in VRF
`Renderer/Shaders/common/lighting.slang`. It samples DC and three linear
directional bands and reconstructs a zonal band. GPU publication packs the
exact mixed-sun response into three separate RGBA layers. The persistent bake
keeps its original SH9 fields, and local-light visibility and attribution keep
their indexed layout.

Compare encoding error, normal-map response, styled contributions and rough-surface
reflection behavior before selecting a compact provider by default. Keep material
shading dependent on irradiance units and receiver metadata, not coefficient count.
An encoding change must version GPU/cache layouts and retain chart isolation;
rough-lightmap reflections must replace the appropriate fallback before SSR rather
than adding another specular contribution. Runtime provider lifecycles remain a
separate migration from this typed technique selection layer.

## Camera visibility versus scene retention

The current Forward+ path rejects draw bounds outside the camera frustum and
uses a depth prepass. It consumes the camera backface flag but does not yet apply
the relay's camera PVS flag. The adapter submits the retained BSP independently
of the engine's world draw list; engine PVS therefore does not provide equivalent
visibility rejection for that retained world. The path tracer already consumes
camera visibility metadata; Forward+ must not be assumed to share that behavior.

Keep the complete scene resident for baking, reflections and shadow queries.
Derive camera-visible draw lists using shared scene visibility/PVS data and
frustum checks, while deriving caster lists from each light's influence. Camera
invisibility must not remove offscreen mixed-shadow casters or retire geometry.
Place reusable CPU visibility policy in scene code, not the path tracer or a
Source-specific native parser. Missing visibility data and uncertain bounds must
fail open. Per-view state must also respect skybox and viewmodel exemptions.

Measure visibility rejection on corridor and open maps separately. Early depth
already removes much hidden fragment work; PVS can reduce submission and vertex
work without necessarily reducing the visible material shading bottleneck.
Occlusion/Hi-Z is a further candidate, not an implemented equivalent of PVS.


### Viewmodel sun-shadow reuse

Viewmodel sunlight has a frozen-world fallback layer and a moving/self-shadow
layer. The fallback is reused only for the same immutable bake scene and exact
fitted projection; a scene replacement, removal, or projection change refreshes
it. Target recreation starts with an invalid cache. The cache follows the ordered
graphics queue, like the world sun maps. Moving/self shadows still update every
frame. This changes neither probe coverage nor mixed-lighting ownership, and it
does not quantize viewmodel poses or projections.

### Standard direct-light composition

The standard material entry point delegates direct illumination to
`shaders/standard-direct-lighting.glsl`. That module accumulates sun and clustered local
responses in the existing order, including attributed visibility, mixed shadows,
and specular. World and viewmodel materials share this entry point; exposure,
emission, and reflection composition stay outside this standard-model accumulator.

Source queries, standard material response and compile-selected shading models
have separate contracts. Resource selection follows the device-resolved plan;
reflection publications/caches and standalone scheduling have their own owners.
The adapted Radiance Cascades PR exercises the receiver contract without teaching
materials its storage. It remains unmerged. Direct ownership is explicit in both
whole-field replacement and baked-direct plus incoming composition, preventing
combined baked energy from being added twice. This is an internal source API,
not a runtime provider registry or material-program loader.

Performance acceptance requires comparison against the unchanged Source 2
profile, including shader work, CPU recording, GPU timings, and memory. Shader
function extraction alone does not establish performance equivalence.


### Ray-query provider lifecycle

`forward/ray/provider.h` owns the optional live scene and reflection continuation.
It resolves device support at initialization, allocates only requested supported
ray effects, selects frame slots after their fences, and prepares diffuse/water
transport descriptors. Reflections retire before their shared scene. The main
renderer schedules this concrete module; no virtual dispatch or provider-ID loop
is introduced. The Source 2 profile retains no live ray scene and skips provider
preparation. Resource access and disabled-path checks are inline.

`shaders/receiver-lighting.glsl` is the shared diffuse contract. It includes
`diffuse-baked.glsl` or `diffuse-ray.glsl` at compilation, retaining the existing
`LIVE_GI` pipeline selection. Both return irradiance divided by pi before material
response. The aggregate flag describes baked direct ownership; a new indirect
provider must not set it merely because it supplies diffuse GI. Receiver queries
own chart visibility and incident reference lookup; standard material code does
not decode that storage. The Source 2 recipe intentionally shares transport and
admitted seeds with automatic captures. Separate publications and standalone
capture scheduling allow live or disabled diffuse without starting a diffuse bake.


### Reflection capture input boundary

Authored capture consumes `probes::CaptureSource` (matching ready scene hash and
optional automatic image) and `probes::CaptureConfig` (reflection transport and
execution settings). It no longer includes or reads `bake::Volume` or compares
diffuse layout settings. `Options::captureConfiguration()` maps the existing
saved keys; no second persisted configuration is introduced. The configuration
header stays CPU-only and does not include Vulkan resource types.

The renderer supplies baked publication readiness for the Source 2 profile,
preserving capture-after-bake ordering. With diffuse baking disabled it can supply
ready retained-scene identity directly, allowing authored capture without any
diffuse volume. Automatic fallback is optional: its absence does not block an
otherwise ready authored set. The bake-controller adapter returns the independent
published image owner without copying images or allocating a new GPU resource.
Submitted capture/composition frames retain that owner through their fences.

Capture radiance is traced from the immutable scene's materials, lights and sky;
it does not sample rasterized lightmaps or wait for a displayed frame. Automatic
captures can therefore finish before diffuse atlas encoding. Their linear color
inputs must still match the diffuse transport: encoded color textures are decoded
once when copied into the transport atlas, while HDR and data textures stay linear.
The display-color helper used by material sampling shares the path tracer's
existing gamma convention; exposure and tone mapping belong after capture.

The shader build applies the existing offline SPIR-V optimization policy to the
two depth-primed world fragment stages. Auxiliary passes retain their separate
compilation policy; this does not change shader authoring or the lighting ABI.

Pipeline compatibility includes compiled shading choices: bicubic lightmap
filtering and depth-prepass policy require replacement pipelines, even though
their bake inputs are unchanged. Updating only the requested options would leave
the old shader specialization or depth-write state active.

Forward automatic exposure supplies a resolved linear material-color guide to the
shared postfx meter. Both backends normalize radiance by material color using the
same function before reduction, adaptation and display conversion. This prevents
dark albedo from being interpreted as weak illumination. The guide is an RGBA8
world attachment (plus its resolve under MSAA), allocated only with automatic
exposure enabled; its bandwidth is an explicit rendering cost to optimize.

For the baked profile, placement, capture transport and combined cache publication
still live in the bake controller. The standalone provider handles the diffuse-disabled
case separately. Default-profile lifecycle migration remains required; the input
boundary alone does not complete interchangeable providers.


### Automatic capture work ownership

`probes::AutomaticCapture` now owns automatic site validation state, fitted
regions/projection audits, selected raw captures, shared capture-ray mapping,
input provenance, filtered cubemaps and the prepared GPU image. Its placement,
selection, ray preparation/completion and filtering operations have no dependency
on the bake controller, diffuse atlases or diffuse probe values. Placement uses compact owned
usable positions with original task indices as spatial seed inputs. State is stored inline in the
owning job: this extraction adds no resource allocation or duplicate ray arrays.

The Source 2 scheduler still lends its transport, retires readbacks after
submission fences, performs optional receiver diagnostics and keeps a combined
cache container. Its reflection image can now publish before diffuse finishing
completes. The standalone scheduler/persistence covers the diffuse-disabled case;
default lifecycle migration and cross-layout physical deduplication remain open.
Keep source ownership and cancellation alive through every worker/submitted frame.


### Automatic query scheduling and image lifetime

`AutomaticCapture::nextStep()` selects placement, validation, fitting, geometry,
selection, capture or completion after the owning preparation ticket/fence is
observed. `record()` borrows `bake::Transport` and `bake::Budget`, emits the same
bounded query batches, advances submitted counters, and returns plain batch
metadata. Pending readbacks keep their query phase with an empty dispatch;
submission does not imply completion. The adapter scheduler retains job owners
and advances completed counters after readback. No virtual callback, second ray
scene, per-pixel branch or additional GPU pass is introduced.

Prepared and published automatic reflection images now have independent shared
ownership. `make_shared<ImageAsset>` constructs the object and control block in
one allocation; `CaptureSource` retains that image directly rather than aliasing
the diffuse volume. Frame-fence retention still protects uploads and sampling.
The diffuse `Volume` no longer stores the reflection image or a duplicate header.
The controller holds a separate image/scene identity, and frame slots retain
reflection upload and sampling owners independently from diffuse owners. Header
and descriptor queries read that publication directly; memory accounting deduplicates
images across active/retired frame references. Neither owner needs to retain the
other after its fences. This adds frame-slot shared ownership, not per-draw or
per-pixel dispatch; matched frame-cost qualification remains required.
The Source 2 image handoff now permits reflection publication before diffuse
activation, using one upload. Default planning/cache scheduling and complete
technique dependency resolution remain coupled.


### Device-resolved resource plan

`provider_plan.h` is a CPU-only boundary between requested techniques and GPU
resource creation. `Capabilities` describes ray-query, fragment-GI and water
limits; `resolveResources()` derives the diffuse provider, shared live scene,
ray reflection/water effects and reflection attachment requirement. It does not
mutate quality settings or introduce another saved preset/configuration.

The renderer resolves this plan at initialization and compatible settings edits.
Ray provider initialization, pipeline/layout selection, render targets, frame
lighting ownership, and viewmodel reflection guides consume that same plan.
Diffuse ownership is represented by one enum; the ray predicate is an inline
query rather than a second mutable selector. No provider dispatch is added to
material shaders. Unsupported live GI retains the existing baked/disabled
fallback. Whole-field live GI replaces combined baked irradiance; incoming-only
composition instead requests a distinct ReceiverDirect publication.

Reflection attachments follow supported sources: SSR, enabled cubemaps or supported
ray reflections. Unsupported ray-only requests allocate no guides or resolve.
`Options::sameTargets` distinguishes zero/nonzero cubemap fallback, so runtime
replacement and in-place update validation agree on the attachment boundary.
Changing a nonzero capture count or toggling cubemaps while SSR is enabled still
preserves target compatibility. For ray-only requests on capable devices, toggling
cubemap fallback conservatively prepares replacement targets as well; this is an
options-edit cost, not work added to rendered frames.
Default automatic capture planning and combined-container persistence follow the
Source 2 recipe, while publication ownership is separate. Direct-only production
and incoming composition are implemented. New providers must connect their
resource requirements and ownership to the central plan; selection does not
automatically load arbitrary shader programs. Performance acceptance remains
separate from this architectural boundary.


### Reflection persistence codec

`probes/cache_codec.h` owns the raw-capture and filtered-image payload codec.
It consumes bounded cache streams and reflection/device limits, with no diffuse
layout, grid, light ownership policy or GPU resource state. Validation retains
capture/projection correspondence, finite HDR values, dimensions, device limits
and the existing padded 32-record disk blocks. Preflight validation still runs
before creating the bake cache's temporary file.

`forward/cache_io.h` provides the existing bounded/checksummed stream machinery;
`bake/cache_io.h` forwards its old internal names for the other cache consumers.
The combined bake cache delegates its reflection section to this codec without
changing its key, schema, payload order or serialized bytes. Optional indexing
adds a section checksum during background persistence.

Reflection transport has an independent input key and optional 68-byte
`.reflection-index` locator. The key includes frozen source content, exact ordered
procedural ray inputs, projection/feather metadata, capture quality, transport shaders,
component/direct ownership and device identity. It excludes diffuse atlas/grid
settings and execution controls. Captured depth confidence is output, not key
material; `projectionInputRecord` avoids scanning radiance for key construction.
The versioned procedural signature includes origin bit patterns, resolution and
unique-owner order without emitting a Point array. CPU ray generation/Point layout
changes must bump its format revision. This is distinct from published ray-byte
provenance, which retains the existing hash and is computed one cube at a time on
a hit. Misses allocate/generate their ordinary complete work list once. The v2
reflection key leaves older independent locators unused; full legacy bake keys
and warm loads stay unchanged.

After fitting, the automatic scheduler can read just the located reflection
section and reuse raw radiance plus filtered images. The bounded reader validates
container identity, file/range bounds and a section checksum before allocating
from counts. Unrelated diffuse corruption does not invalidate that section.
Missing, cancelled, stale or corrupt indices fall back to ordinary capture.
The index is atomically published only after the containing bake is replaced;
its payload contains no paths or duplicated cubemap texels. The existing combined
cache warm-load path remains unchanged.

Legacy capture records omit explicit blend distance. Reuse validates the newly
fitted projection against the filtered header and keeps new fitting metadata
while moving cached radiance. It must not infer feather widths from incomplete
legacy raw metadata. Exact input/radiance/image provenance remains unchanged.

This is independent lookup, not fully independent scheduling or physical storage.
Placement still runs before lookup and is seeded from diffuse planning data.
Combined containers still store their original full payloads; the locator avoids
a second sidecar image but does not deduplicate old/new bake containers.
Publication timing and persistence still share the bake scheduler. Worker I/O,
checksum cost and transient cache-hit memory need representative qualification;
no frame/draw/shader work is added by the locator path.


### Reflection spatial inputs

`probes::PlacementSeeds` contains the placement domain and usable positions with
original indices, kept in task order. The fitting/selection implementation
accepts these fields directly. `placement_grid.cpp` adapts the current diffuse
grid and preserves original indices and ordering for distance ties; legacy CPU
callers retain their existing helper signatures. Candidate-site-only requests
build only a domain, without copying point arrays.

Automatic capture prepares one compact spatial snapshot on its worker, reuses it
through validation/fitting, and releases it before capture-ray allocation. It no
longer needs a diffuse grid in the placement worker API. This incurs transient
cold-preparation storage (up to 16 bytes per input task) and a copy;
it adds no frame-rendering allocation or shader work. Its cold-bake cost must be
qualified rather than described as allocation-free. Persisting/recovering the
baked profile's spatial inputs and migrating its capture scheduling remain pending;
standalone geometry planning and persistence have their own path.


Placement snapshots filter unusable geometry while gathering positions, preserve
original IDs for distance tie-breaking, and avoid an array indexed by every grid
slot. Core fitting streams this compact input instead of repeatedly touching SH
records. Synthetic placement comparisons cover dense/sparse inputs and open/BSP
rooms, with identical origin/bounds/count identities. This is CPU preparation
work, not a GPU frame-time or complete bake-time result; small-budget copy costs
and representative map qualification remain part of performance acceptance.


### Source 2 / s&box shader-facing API direction

The [shading API design](shading-api.md) records the audited reference and current
contracts and the pinned s&box reference. Resource ownership and material authoring
are distinct boundaries.
Materials evaluate Surface values, shading models apply BRDF/composition, and
lighting-source queries supply lighting/visibility independently of material response.
Local/sun samples, receiver-local enumeration/context, diffuse queries and shared
environment reflection radiance are in place, including standard composition and
water query integration. Water retains its explicit optical policy. Host-supplied
shader programs and single-file compilation remain deferred; visual/performance
qualification is not implied by the shared API.

### Automatic reflection completion ownership

`AutomaticCapture::record` borrows the shared transport and budget. Its matching
`observe` consumes fenced site, projection and radiance batches, updates provider
completion counters and writes provider-owned capture storage. The scheduler
submits each range exactly once and may deliver different slots out of order.
Site/radiance batches validate finite irradiance before publishing any result;
projection assessment retains its own range/duplicate validation. No callback,
virtual dispatch or extra ray/result array is introduced by this boundary.

For the baked profile, diffuse planning still provides placement seeds and the
bake controller orders preparation/filtering, while image publication has its own
readiness handoff. Completing default lifecycle migration must share prepared
transport resources rather than constructing another scene for each technique.

### Shared transport scene and independent consumers

`bake::Transport` now separates a retained scene owner from consumer-local
execution state. The scene owns frozen geometry/material/light buffers, light
proposal trees, acceleration structures, texture atlas/views and upload scratch.
Each consumer owns its descriptor pool, dispatch/result buffers, constants,
optional live-light overrides, indexed receiver storage and timing queries.

After the preparation fence, `releaseBuildInputs` retires scene build scratch
and marks it available for sharing. A preparation worker can then call
`initializeShared(prepared)` to retain that scene and allocate independent
execution state. All options and direct-light ownership policy are inherited;
this API does not silently reinterpret the scene for another lighting policy.
It does not repack materials, recapture textures or rebuild acceleration. The
original transport may retire after consumer initialization, provided its own
submissions have completed. Consumers may submit different work using the same
slot index without overwriting one another's constants or readback storage.

The normal Source 2 recipe deliberately uses one transport and work budget.
Capture publications and standalone scheduling have separate owners; a future
coexisting transport consumer must satisfy the frozen-policy/fence contract
before sharing scene storage. `memoryBytes` retains its legacy single-consumer total; renderer
statistics use the split shared-scene/private-consumer accounting described below.
Shared ownership is acquired on preparation, not copied for every dispatch.
No shader, descriptor binding layout or GPU dispatch algorithm changes here;
CPU and complete frame-performance acceptance remain separate requirements.

### Diffuse-independent reflection seed planning

`AutomaticCapture::planSites(source, count, cancellation)` can plan reflection
placement without a diffuse grid. It gathers bounds from explicit map bounds or
frozen geometry, distributes a bounded candidate grid by scene aspect ratio,
and includes the existing BSP room/hint candidates. These are candidates only:
all standalone fallback points pass through the provider's hardware site
admission before fitting. Rejected points cannot become fallback capture origins.
BSP fits still pass through projection geometry assessment before selection.
Planning retains positions and stable IDs, not diffuse SH or lightmap storage.

The existing Source 2 bake uses the other overload, moving its already-admitted
`PlacementSeeds` into the provider. That path adds no duplicate admission queries
and retains its existing placement identities. Planning/fitting live in
`automatic_placement.cpp`; image creation/filtering remain in the image-facing
capture implementation.

Standalone candidates are capped at 4096, with budget derived from capture count.
This is an independent provider entry point, not a newly enabled runtime mode.
Representative map coverage, top-level independent scheduling/publication and
cache persistence still need qualification and integration. A synthetic open
scene or room is not evidence of adequate coverage on every map.

### Standalone automatic reflection controller

When diffuse baking is disabled and the cubemap budget is nonzero, the renderer
runs `probes::StandaloneCapture`. It uses only the retained static source,
`CaptureConfig`, capture count and projection tolerance. It owns independent
worker tickets, geometry admission/fitting, radiance capture, filtering and image
publication; it never asks for a diffuse volume or lightmap readiness.
Per-slot receipts retain query owners and upload/sampling images until their
fences complete. Source replacement cancels pending work and clears the old map's
publication. Execution-only budget edits preserve lighting. Invalid or wholly
unusable placement stops with a provider status instead of retrying each frame.

Compatible target replacements retain this controller. Preparation reads only
constructor identity and an atomic used marker; queue-idle activation rechecks
the marker because the old renderer may first use the provider after worker
preparation. Only the active render thread advances its mutable state.
Published images retain no transport scene once all query receipts retire.

The normal Source 2 bake path is unchanged and does not schedule this controller's
capture work. This alternate path currently builds one transport for its frozen
source and releases it after publication; it does not yet borrow a scene from a
concurrent compatible provider. Disk persistence is independent, as described
below. Receiver-guided repair and dedicated UI progress/status wiring remain
unfinished. Additional concurrent scene sharing requires compatible frozen
transport policy; it is not a prerequisite to parallelize the default recipe.
Real-map coverage and CPU/frame performance qualification remain open.

### Independent reflection persistence

Standalone captures persist a reflection-only snapshot: raw capture radiance,
projection metadata and filtered HDR texels. The key includes the frozen source
content, capture count/quality/tolerance, an explicit CPU planner/filter/defaults
version, atlas/radiance shader fingerprint and device/driver/limit provenance.
Source identity includes BSP data and capture hints. Diffuse atlas/probe settings,
batch size, timing budget and disk-cache policy do not enter this identity.
Increment the standalone key's CPU version when placement, filtering or fixed
transport defaults change. A warm hit bypasses admission, fitting, acceleration
construction, radiance queries and filtering; image preparation/upload still run.

Files live under the existing Forward+ cache directory in
`reflections/<key>.reflection`, using bounded/checksummed streams and atomic
replacement. Missing, stale, invalid, truncated or corrupt files are normal
misses. The existing disk-cache setting controls this provider too. Enabling
persistence does not force an otherwise unnecessary lighting restart.

`cache_io::Persistence<Snapshot>` is the common CPU-only background writer. The
bake and reflection adapters supply their own immutable payload, memory charge
and serializer. The queue preserves one active/one pending write and a combined
retained-byte ceiling. Standalone snapshots and reads are capped at 256 MiB;
larger captures still publish but skip optional persistence. Writes are submitted
after publication without waiting for disk. No renderer, GPU image or transport
is held by the standalone disk snapshot. Orderly shutdown drains/joins writers.
The bake adapter keeps its existing budget and serialization format.

This is independent persistence for the standalone planner. It does not deduplicate
individual cubemaps across the older combined cache and standalone layouts, or
complete migration of Source 2's default capture scheduling to independent owners.

### Default reflection readiness and diffuse finishing

`Job::finishDiffuseAssets` owns lightmap denoising, atlas encoding, styled diffuse
preparation and surface binding creation. The reflection finishing worker calls
it after capture completion/filtering, preserving existing work and order.
`reflectionReady` is a release/acquire handoff for the completed immutable image;
the worker never touches that image after signaling it. The render thread may
upload/publish it while diffuse finishing continues, and retains upload/sampling
owners through frame fences. Later diffuse activation reuses the image and skips
its upload. The same handoff applies to successfully prepared cache hits.

This adds no worker task, capture query, filtering pass, ray array or image upload.
The readiness poll runs only while a bake job is pending; the steady active-volume
path does not poll it. Reflection shading can start earlier during loading, so
this is not a claim of identical transient GPU frame cost. Authored captures keep
the baked profile's transport priority until diffuse publication, preventing two
independent transport budgets from stacking during styled work.

Memory reporting observes private preparation outputs only after ticket completion;
independently published images are counted through the fenced image owner and
deduplicated when a completed job still references them. The deterministic
`reflection_publication.cpp` test links a paused test denoiser to prove publication
before diffuse completion, image identity through later activation and retained
image validity on cancellation. No production timing hook or artificial delay
is used. Default planning/receiver audits/combined persistence are still not a
fully independent reflection controller.

### Completed reflection payload ownership

`probes::CapturePayload` is the common CPU representation of raw captures and
filtered HDR data. Standalone cache and indexed-section adapters use the same
payload type. It owns no diffuse grid/atlas, scene, scheduler, transport or GPU
image. `AutomaticCapture::retainPayload` moves completed vector storage into an
immutable shared owner once; `captureView` and `filteredView` select preparing
or retained storage. Mutation/query APIs reject a retained payload. The baked
profile retains it after filtering (and after cached projection restoration),
before signaling image readiness.

Runtime bake-cache snapshots retain that component through `reflectionOwner`;
legacy cache decoding and CPU construction still use inline capture/specular
fields. Snapshot read views choose the retained component when present. The disk
adapter uses those views and includes shared storage/control allowance in its
memory charge. No large capture/texel array is copied, no new cache file is
written, and the existing combined container bytes/key remain unchanged.

Retention adds a preparation-time payload/control allocation and transfers fixed
metadata; it is not allocation-free. Image sampling and steady rendering do not
retain or query this CPU payload. Default persistence still starts with the
combined snapshot after diffuse activation. This separates storage ownership;
it does not yet independently schedule the baked profile's reflection persistence
or physically deduplicate its combined containers.

### Reflection capture storage

`probes/capture_cache` owns CPU-only reflection payload persistence. Standalone
capture keys describe planner, shader, quality and device provenance; they do not
include diffuse layout or execution budgets. `CapturePayload` remains the common
raw capture and filtered HDR representation.

The same module provides content-addressed shared blobs. Their keys include a
storage domain/version, serialized byte count and checksum. Serialization and
fingerprinting use one codec, so changes in raw radiance, filtered texels or
projection metadata change the stored identity. Existing objects are checksum
verified before reuse without allocating decoded capture arrays. Missing or
corrupt objects are ordinary misses; writes are atomic and cancellation-aware.
These are local cache integrity checks, not cryptographic authentication.

Default runtime snapshots with a retained reflection owner now store one shared
blob, then atomically publish the diffuse container referencing its numeric key.
Bit 256 in the container flags selects that reference; old inline containers
remain readable. Direct CPU writers default to the legacy inline format. Failure
to save a blob falls back to inline storage, within the existing writer thread.
The independent reflection index accepts legacy section locations (version 1)
or shared blob keys (version 2). Full diffuse reads use their own stored blob key,
so removing or replacing the index cannot redirect them.

Strict readers treat a missing/corrupt blob as a cache miss; the default controller
can recover the reflection component as described below. Old binaries cannot read
new reference containers. Existing inline caches are not automatically rewritten,
and garbage collection must treat referenced blobs as live. Default planning/scheduler separation, automatic garbage collection,
real-map performance acceptance and playable deployment remain unfinished.

### Automatic reflection image handoff

`AutomaticCapture` owns worker completion and one-time image upload state for
both default and standalone scheduling. The worker seals its prepared image with
a release store; the render thread acquires readiness and records an upload only
once. The returned shared image must stay in the submitted frame until its fence
completes. The provider rejects sealing a missing/already sealed image and rejects
further capture mutation after sealing. The image and retained CPU payload have
separate lifetimes.

The default bake job no longer owns reflection-ready/published flags. It can bind
an early reflection image while diffuse finishing continues, then reuse that image
at volume activation. The default job retains initial transport/diffuse preparation
and final whole-recipe finishing. AutomaticCapture owns intermediate placement
preparation; standalone filtering also uses that owner. The recipe joins both
owners before handoff and keeps diagnostics/admitted-seed reuse under its
existing single GPU budget.

### Automatic reflection CPU preparation

`AutomaticCapture::prepareNext` advances the provider's CPU placement stages:
site planning, fitting admitted sites, then capture selection. GPU site/projection
checks must retire through the existing provider readback API before another CPU
transition. A caller cannot submit admitted seeds after planning has begun. The
requested placement count and device capture capacity remain distinct, preserving
candidate fitting when the device can publish fewer images.

Default and standalone controllers use this entry point inside their existing
preparation tickets. The default host supplies moved admitted diffuse seeds only
at the first transition; the standalone host omits them and uses geometry seed
admission. Selection preserves the existing candidate reporter. No diffuse grid,
atlas, worker queue, or transport is owned by this CPU preparation API. The default
recipe still supplies borrowed seeds and diagnostics/cache inputs. Its initial
preparation ticket and transport budget stay recipe-owned. Placement/fitting/
selection preparation belongs to AutomaticCapture; final Source 2 finishing stays
on the recipe ticket because it also finishes diffuse assets.

### Planned reflection cache policy

`capture_cache::plannedKey` owns identity for selected captures. Transport shader
fingerprint, device limits, lighting-component mode and direct-ownership bytes
are explicit inputs; no diffuse grid or lightmap setting enters the key. The
historical bake-cache function delegates to this identity implementation, retaining
its shader-byte fingerprint and existing key format for compatibility.

`AutomaticCapture::prepareRadiance` looks up selected captures, validates restored
projection/radiance using the existing restore contract, and generates rays only
on a miss. Its `Planned` request is borrowed synchronously on the worker; ownership
bytes are not retained. An empty directory skips lookup and identity hashing.
Default host provenance construction also skips shader hashing/style scans when
no cache is available. Standalone cold captures use the same preparation method
without a planned-cache request; standalone warm lookup remains before placement
and transport creation.

The default host still supplies transport provenance, admitted placement seeds,
diagnostic scheduling, preparation tickets and the shared transport budget. This
moves cache/reuse policy, not the entire scheduler. Full frame-time acceptance
and independent default technique scheduling remain open.

### Reflection submission identity

Frame submissions carry `CaptureStep`, a small resource-independent stage type.
The default scheduler shares its existing first/count range with that stage,
replacing three reflection booleans without a second range or submission array.
Both schedulers retire a typed `AutomaticCapture::Dispatch`; the provider rejects
zero/truncated result ranges before updating completion. Its `workType` maps only
GPU query stages to adaptive budget categories and rejects CPU preparation stages.
The existing job/frame owners and shared budget still govern fence lifetime and
throughput. This does not transfer default worker tickets or transport ownership.

### Missing reflection component recovery

The default controller reads combined caches with `ReflectionRead::RecoverMissing`.
A verified diffuse container whose external reflection blob is missing, corrupt,
or incompatible retains its atlas, irradiance, mixed masks and styled data.
Strict readers still require every component. Recovery is reported explicitly in
`Snapshot::missingReflections`; malformed diffuse data remains a complete miss.

Only recovery loads reconstruct the admitted probe trace positions from dense or
indexed origins and stored relocation offsets. The controller prepares one
transport and schedules reflection placement/capture/filtering directly, bypassing
diffuse queries, denoising and atlas encoding. The existing persistence thread
then publishes a repaired combined reference, allowing the following complete
warm load to skip capture. Complete warm loads allocate no reconstructed Point
array. Cached diffuse lighting can publish before recovered reflections. Recovery
uses the ordered Source 2 recipe; live/disabled diffuse uses the standalone
capture lifecycle. Additional scene sharing must preserve frozen transport policy.

### Diffuse volume publication boundary

The diffuse asset encoder finishes SH/style storage, surface pixels and geometry.
It does not retain reflection placement admission or advance scheduler flags.
The Source 2 recipe performs those transitions after encoding completes, on the
same preparation worker and in the existing order. The worker's ready ticket
still gates all render-thread reads of the completed assets and transition state.

The final combined worker is retained by the recipe job's preparation ticket,
not the reflection provider's placement/filtering ticket. It still queues once
and performs capture completion, diffuse encoding and recipe transitions in
order. Job readiness, error propagation and cancellation join both ticket owners;
obsolete/submitted jobs retain their normal owners. Sealed reflection-image
release/acquire publication can still occur before the whole recipe finishes.

`bake/diffuse_publication.cpp` builds and uploads one diffuse `Volume`: irradiance,
styles, mixed visibility, surface atlas, bindings and optional sun depth. It reads
no reflection capture/image state and does not select or publish reflection assets.
The controller composes its result with completed reflection metadata and images,
then performs the existing status/persistence/job-retirement transition. The split
adds no volume/image allocation or GPU pass; the existing construction runs once.

During reflection recovery the prepared diffuse volume publishes once before
capture work starts. Final activation reuses its buffers/images; it does not recreate or upload
diffuse resources or change diffuse content metadata. Reflection diagnostics
and optional attachments publish separately. Published diffuse GPU data is unchanged. Workers must
not read the render-thread `publishedDiffuse` owner; preparation inputs remain
in their private job.

Local-reflection image uploads have explicit owners in their originating frame
submission. Retirement never discovers their staging through a volume that might
have gained attachments later. Memory reporting deduplicates the frame-held image
with published reflection/job owners. Sun-depth dependencies still complete before early diffuse
publication. Default independent scheduling and matched CPU/frame performance
remain open; optional late-local-layer combinations need broader map coverage.

### Optional local reflection source

`probes::LocalCaptureSource` owns prepared local image layers, their coverage plan,
ready-layer mapping and immutable receiver evidence. It is a reflection-only
publication, independent of `bake::Volume`. Default activation publishes the
completed source after its preparation ticket and binds its upload to the
originating frame. Source invalidation retires it independently of diffuse data.

The optional local-selection path obtains this source directly from the controller;
it no longer reads local layers or evidence through a diffuse volume. Its existing
disabled early return is preserved, so the default material path adds no local-source
lookup or shared-pointer copy. Selection workers retain their source image/evidence
inputs; submitted uploads retain their image until the matching fence. Memory
reporting deduplicates published/job/frame owners. Controller scheduling still
coordinates their preparation; the new source is not a separately scheduled
producer by itself.

### Independent content diagnostics

Diffuse `Volume::content` contains only `DiffuseContent` fingerprints. Reflection
`CaptureContent` belongs to the capture provider and publishes through the image
release/acquire handoff. The controller combines those fixed-size values for the
existing statistics/JSON schema, including reflection readiness before diffuse
publication. It never writes reflection fields into a published diffuse volume.

The default preparation worker computes capture RGB/input fingerprints and the
filtered-image fingerprint once. Streaming `HashStream` covers the exact header
and texel bytes used by the legacy serializer, preserving hash values without a
joined image allocation. Cancellation is checked between bounded chunks. Normal
activation performs no capture scan or serialized-image hash. Explicit capture
dumps still serialize the image when their debug prefix is requested. Standalone
image preparation does not request these diagnostics, preserving its previous work.

This removes one render-thread preparation cost; it does not establish the full
no-overhead frame gate or complete independent default scheduling.

### Shared transport session ownership

`bake::TransportSession` contains the frozen source owner, mutable transport
consumer, adaptive budget and cancellation source. Default bake and standalone
reflection jobs embed it as a nonvirtual base. Their existing frame/worker owners
still retain the concrete job; there is no separately allocated session or shared
session pointer. Provider-specific state and preparation tickets stay in the
concrete jobs.

The Source 2 recipe intentionally sequences its techniques through one consumer
and budget, retaining admitted-seed and GPU-work reuse. Separately scheduled
providers can use the existing fenced `Transport::initializeShared` contract for
immutable scene sharing. The default recipe retains a single consumer rather than
allocating parallel execution state without a need. Additional coexisting
consumers need their own qualification; complete CPU/frame acceptance remains open.

### Shared transport memory accounting

`Transport::memory` separates shared scene buffers/images/acceleration from private
consumer dispatch allocations and supplies borrowed identities for each domain.
The legacy `memoryBytes` total remains their sum, preserving its existing category
coverage. This is reported transport memory, not a new full Vulkan allocator census.

One `TransportMemory` collector spans default/authored/standalone controller snapshots in
the renderer. It counts a scene once and every distinct consumer once, even if a
consumer appears through several retained frame/job owners. Its normal eight
entries are inline; cancellation bursts can spill without truncating accounting.
It retains identities only for the synchronous snapshot, never GPU objects.
Future providers using shared transport must pass this collector too.

This enables correct accounting for shared-scene consumers; it does not itself
make current default/standalone jobs share a scene, transfer their tickets, or
prove no-overhead gameplay performance. Those remain separate qualification work.

### Secondary capture work admission

Authored capture accepts `captureReady` separately from its automatic image/source
identity. The Source 2 scheduler grants this work only when the baked-lighting
controller reaches `REMIXAPI_BAKE_READY_EXT`, including during reflection-only
recovery. An early diffuse volume or automatic image does not grant a second
capture budget. The authored producer can retain its published image while paused;
when admitted, its existing job/worker/fence scheduling resumes normally.

Authored memory reporting participates in the renderer's shared transport collector.
Buffer totals exclude the scene's image and acceleration categories rather than
counting those categories both in buffers and again separately. Sharing an authored
consumer with a default prepared scene still requires compatible source/options and
policy provenance; this admission/accounting change does not enable that reuse.

### Retained reflection placement admission

The Source 2 controller retains immutable reflection placement seeds separately
from the diffuse `Volume`. Preparing a diffuse publication no longer copies or
owns capture-placement metadata. Early diffuse publication and final activation
publish the retained admission once; final activation after early publication
reuses it. Reflection-only edits preserve the admission together with compatible
diffuse data, while full source/diffuse invalidation drops both.

A refresh job takes its own immutable seed owner before preparation is queued.
Workers never read the controller's retained owner, and obsolete/submitted jobs
retain their inputs through normal cancellation and fence retirement. This moves
an existing shared ownership reference; it adds no scene traversal, allocation,
GPU resource or pass. Default ordering remains an explicit recipe decision,
independent of the capture publication lifetime.

The retained image, optional local source, placement admission, source identity
and content diagnostics are grouped in `probes::CapturePublication`. It owns no
diffuse volume, source snapshot, worker, transport or scheduler. Borrowed source,
header and descriptor views live with that capture state. The controller retains
its existing publication order, explicit invalidation policy and frame-owned
image references; grouping does not allocate another owner or add dispatch.

### Source 2 recipe finishing

`bake/source2_finish.cpp` owns the default recipe transition from completed
transport to reflection publication and diffuse assets. The reflection scheduler
submits it on the existing recipe preparation ticket. It preserves the shared
transport budget, reflection-first finishing order, cancellation ownership and
early image publication; it does not create another job or frame-time dispatch.
Individual reflection and diffuse encoders remain responsible for their assets.
Default ordering and the shared budget remain explicit recipe policy. Alternative
recipes connect their own admission/source handoff rather than changing material
queries or duplicating the Source 2 consumer.

### Reflection reference provenance storage

`probes::ReferenceProvenance` is a resource-free producer contract: a domain
identifies the lighting components/convention, and `inputs` identifies the frozen
lighting inputs and recipe within that domain. Either zero means unavailable.
It is distinct from image-output fingerprints and projection/coverage identity.

An `ImageAsset` retains this provenance per layer on the CPU. Source construction
accepts a uniform producer identity; composition and local selection copy the
identity from the same source layer as normalization SH. Empty images expose no
reference layers. GPU metadata, descriptor layouts and shader inputs are unchanged.
This costs a fixed 1 KiB per CPU image owner without another allocation.

Default automatic, authored and local producers assign the Source 2 static
combined-reference domain from their frozen combined-lighting input identity.
Warm-cache reconstruction uses the validated job inputs; image owners never read
current frame state to relabel old captures. Projection edits retain source-layer
identities. Sampling quality and output/placement hashes are not component domains.
Other lighting-component recipes must supply another domain or stay unavailable.

Diffuse publication retains the same receiver identity only for a combined field
with direct diffuse ownership. Receiver-direct and partial fields stay unavailable.
Capture scene admission retains the full frozen content identity separately from
the diffuse component hash.

Automatic, authored and selected-local bindings select metadata against that
receiver publication identity. A nonempty image retains two aligned views in one
buffer allocation: original normalization and neutral (zero coefficients).
Radiance, projection and priority metadata are identical. Compatible uniform
provenance selects the original view; unavailable, mismatched or mixed provenance
selects neutral. Mixed sets currently neutralize the whole image rather than
normalizing only a subset of layers. This is safe but conservative for future
mixed-component producers.

The shader arithmetic, descriptor layout and GPU instruction path are unchanged.
Frame preparation resolves the binding once, after provider publication. SSR,
water and viewmodel setup consume that frame's `reflectionProbes` snapshot;
provider frame owners retain the images through the existing fence. This avoids
repeated selection/identity queries and keeps the passes on one publication.
Frames without consumers skip selection. Binding adds a CPU identity comparison,
without a layer scan. Nonempty images add
one aligned `GpuHeader` of retained metadata (11,280 bytes before alignment);
empty fallback images reuse one view. Allocation count is unchanged. This memory
tradeoff and broad frame-time acceptance remain part of performance qualification.

### Direct-only material dependencies

Frozen scene creation computes combined and receiver-direct material identities
in one pass. Receiver-direct excludes the roughness scalar, image content and
roughness remapping: straight visibility and measured smooth-boundary transport
do not evaluate them. Combined transport keeps its existing hash byte order.
The direct domain is versioned independently, so older direct caches miss once.

Ordered receiver-binding identity uses the same direct records, while weak live
material/surface pointers and instance/chart identities remain mandatory. An edit
to the same live material can retain a compatible direct publication; replacing
the material requires rebinding and may recover its data through the disk cache.
Alpha coverage, measured optical inputs and all other conservative material
dependencies remain in the direct key. No shader or frame-loop query is added;
snapshot preparation hashes a second small record stream without rereading image
pixels. Broader material dependency pruning and real-map reuse timing remain open.

### Reflection image selection before binding

CaptureProviders exposes the selected authored/standalone ImageAsset as a borrowed
immutable view. Provider/frame owners retain its lifetime. Frame setup first
selects local overrides, then this image, then the shared capture fallback. Only
the winning image prepares reference-qualified descriptors. The reflection
provider has no diffuse-controller dependency and never eagerly evaluates the
shared fallback for an authored or standalone replacement. The frame descriptor
snapshot still serves world reflections, viewmodels and water.

### Exact chart visibility

The local light source can project whole-chart occlusion proofs onto the current
runtime light order. Unknown and partially visible lights stay eligible. A
single-word table can intersect the cluster membership mask before enumeration.
Small runtime lists can also use the membership header without a chart table.
Wider tables keep the ordinary cluster list and check each runtime index before
loading its light record. The projection has an 8 MiB allocation limit and
publishes only for the matching light order and row width. Until it is ready,
the original per-light visibility lookup serves the receiver. Entries in the
baked fallback tail never use runtime-prefix mask bits.

### Stable styled-light composition

Styled light weights can reconstruct their signed SH9 contributions during
shading. `forward/styled_lighting` provides a derived cache that composes complete
current weights into the existing surface atlas and probe buffer when they settle.
This is derived runtime data, independent of persistent bake identity; toggling a
light must not trigger a map rebake. The material and lighting query API stays
unchanged.

Publication matches both the immutable source and exact weights. Until a
matching composition completes and passes finite/range checks, the original
descriptors and reconstruction path remain active. The cache waits 100 ms for
stable weights. Each chunk covers at most 131,072 elements, or 262,144 for a
bake with one style group. A chunk advances after its owning frame fence and
completion event. Cancelled recordings retry. Output allocations, including
retired frame owners, are capped at 512 MiB or one eighth of the largest
device-local heap, whichever is smaller. Frequent changes, unsupported
layouts and overflowing outputs retain the original path.

When all style weights are zero, receivers sample the immutable base and skip
sparse style lookups. The last completed result may be retained for up to two
seconds on the base field when its allocation fits within half the cache
budget. Returning to the same source and weights can reuse it without a
dispatch. Source changes and allocation pressure retire it.
Only a complete surface-and-probe publication can clear the existing styled
payload flag. Preserve signed coefficients, sunlight metadata, visibility tables
and chart boundaries. Compose full current contributions rather than subtracting
a rounded reference contribution, which can leave light when a group is off.
The compact probe output omits style storage and relocates the unchanged local
visibility tail. Surface output retains the uploaded layer layout, alpha and
unit-light fields. Explicit half rounding avoids device conversion truncation;
composed fields also inherit hardware filtering's subtexel weight precision.
This is a bounded precision change, not a claim of bit-identical samples.
Experimental coarse-transfer sampling currently declines composition.

The surface format owns the layout of the uploaded lighting fields. Upload
planning and composition derive the diffuse prefix length from that format.
Compact diffuse adds current style contributions to four bands before zonal
reconstruction. The opt-in packed RGB format for sunless bakes stores all
nine RGB coefficients in seven layers. Probe lighting composes full SH9
with either format. The surface pass preserves sunlight and local-light
fields outside the diffuse prefix.

Compact diffuse also supports opt-in sparse patches. Patches include the
border texels required for bilinear filtering. The planner uses dense
composition when the padded patches would dispatch as many texels as the
full atlas.

The cache is the normal baked-lighting path, with the original representation
retained as its correctness fallback. `REMIX_DEBUG_DISABLE_STYLE_COMPOSITION`
provides a diagnostic control. Dense composition uses the existing shader
bindings and preserves the material API and persistent bake format. Frequent
styled animation still uses per-sample reconstruction.


## Conservative moving-shadow coverage

Local moving maps retain the existing 4x4 receiver-plane-corrected tent filter.
`shadows::includeCoverage` unions submitted moving-caster AABBs in each cube
face's projected domain. Unknown or near-plane-crossing bounds keep the whole
face; transform error widens finite bounds. The frame owns these rectangles,
and a light's internal coverage-valid bit preserves the legacy query when no
coverage is supplied. This adds no public API fields or persistent bake data.

A receiver outside the union, expanded by the complete filter footprint, needs
no moving-shadow samples or attributed diffuse correction. Receivers near cube
seams retain the original cross-face filtering. Static visibility is independent:
uncovered/unbaked receivers still use their ordinary static shadow path.
Viewmodel self casters use a separate map and bypass the world coverage rejection.
Coverage is recomputed from complete submitted caster commands, including
offscreen actors, rather than from camera-visible draws.

`REMIX_DEBUG_DISABLE_SHADOW_COVERAGE` disables the coverage decision for
qualification with the same shaders and resource layout. It does not change
shadow-map rendering, filtering or the saved bake.

Shadow selection sorts lightweight light identity/index/range/priority records.
It builds the six projection matrices only after a light owns a shadow slot,
including outgoing lights during their fade. Candidate ranking, duplicate IDs,
stable slot ownership and projection invalidation keep the same policy; no
per-light matrix cache or camera-dependent invalidation path is needed.


Runtime light preparation keeps invariant angular work outside material shaders.
`LightData.shaping.x` holds the inner-cone cosine computed from the authored outer
cosine and fractional-angle softness. The bake transport retains authored softness;
its separate emitter query performs the original conversion. Runtime material and
lighting queries otherwise keep their existing contracts. Identity model transforms
reuse the geometry's current finite, ordered bounds; other models retain corner
transformation. Neither optimisation adds a persistent cache or renderer option.


### Unchanged skinned pose reuse

Forward+ reuses a completed frame slot's posed vertex/index upload when its immutable source surface and complete bone-matrix vector still match, following the path tracer's exact-pose policy. Changed sources or poses follow the existing skinning path; unused entries retire with the existing bounded frame-slot pool. No shader, lighting technique or quality setting changes. Diagnostics expose posed conversion/reuse counters. Reuse never crosses frame-slot ownership, and source expiration or any changed bone matrix invalidates it.


### Moving-sun receiver coverage

Sun cascades retain conservative XY unions of the submitted moving-caster bounds. A baked receiver outside the union plus the full 4x4 filter footprint returns clear moving visibility without sampling the map. Frozen-world fallback receivers keep the complete filter. The viewmodel uses its own world-moving/self-caster union and projection. Unknown bounds retain full coverage; projected float-error padding handles distant origins and narrow orthographic projections. The projection-bound helper is shared with local cube-face coverage. This changes receiver filtering only: it never removes offscreen casters, changes baked lighting, or reduces shadow resolution.


### Reusing unchanged local shadow depth

The world local-shadow maps retain completed moving-caster depth when the selected light projection and complete caster inputs are unchanged. `shadows::MovingCache` owns the bounded CPU snapshots beside those GPU targets. It compares immutable surface ownership, model/index ranges and full bone matrices; alpha-tested draws also compare immutable albedo ownership, prepared alpha/UV inputs, the bound sampler and its filter/wrap state. Updatable textures, expired sources, oversized lists and inactive/reassigned slots invalidate reuse. Viewmodel self maps remain live. This does not use main-camera visibility to discard offscreen shadow casters.

Scene mesh submission weakly shares exactly equal surface payloads up to 1 MiB through a bounded 512-entry content lookup. A fingerprint only selects a candidate; full payload equality is required. Mesh lifetimes, update streams and temporal correspondence stay independent. This lets recreated transient meshes benefit from existing geometry uploads and shadow identity without comparing vertex arrays for every light. Neither cache adds a GPU image, shader permutation, quality setting or public ABI. The owner must discard cached depth state with its targets after an abandoned recording or failed submission, following the existing queue-ordered static-shadow contract.


### Small frame-only diagnostics

Set `REMIX_DEBUG_FRAME_PREFIX` to a fresh absolute filename prefix and create
`<prefix>.frame.request` after the desired scene/camera is ready. The render
thread writes each available frame-data suffix once, including prepared lights,
draw constants and shadow policy. This does not require a full bake capture,
surface atlas dump or changes to rendering features. The legacy
`REMIX_DEBUG_BAKE_CAPTURE_PREFIX` and its capture/request gates remain supported.
Frame captures are private diagnostics; keep them under `_work/reports`.


### Receiver profiling categories

Optional receiver GPU scopes and fragment counters follow the pipeline used by each emitted receiver run. A partially charted source mesh can emit fully mapped and probe-only runs; its source classification is not a measurement of the generic partial-receiver shader. Consecutive equal categories share a scope without reordering draws. Depth, terrain, live GI and viewmodels retain their own pass categories. Query capacity remains bounded and omitted ranges are reported; instrumented timings are diagnostics, not FPS acceptance measurements.


### Stable world sun cascades

World sun cascades fit their receiver-frustum corners with a rotation-invariant sphere before snapping the light-space XY centre to texels. The outward-rounded radius keeps small inverse-camera rounding changes from continuously rescaling the grid. This uses a wider, stable footprint instead of the previous per-frame tight AABB; shadow image resolution and filtering are unchanged. Depth still includes all submitted caster bounds, including offscreen casters. Baked/moving ownership, local cube shadows and the separate viewmodel projection are unchanged.
