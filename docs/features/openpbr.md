# OpenPBR Surface

[OpenPBR Surface](https://academysoftwarefoundation.github.io/OpenPBR/) (Academy
Software Foundation, specification 1.1) describes a surface as a stack of
layers: a base that is a metal or a dielectric over a diffuse or scattering
body, a clear coat over it, and fuzz over that. The path tracer shades a
material as an OpenPBR surface when it carries `remixapi_MaterialOpenPbrEXT`.
Forward+ and the raster backend shade the material as they do without it.

An OpenPBR material is an ordinary opaque material with more parameters: what
OpenRemix already has a field for keeps that field, and the struct holds the
rest. On a translucent material the struct makes an OpenPBR glass
([below](#glass)).

| OpenPBR | Source |
|---|---|
| `base_color` | albedo texture times `albedoConstant` |
| `base_metalness` | `metallicConstant` or the metallic map |
| `specular_roughness` | `roughnessConstant` or the roughness map |
| `geometry_normal` | the normal map |
| `geometry_opacity` | opacity, alpha test and blending |
| `emission_*` | emissive colour, intensity and texture |
| `thin_film_*` | `remixapi_MaterialIridescenceEXT` ([iridescence](iridescence.md)) |
| `subsurface_*` | `remixapi_MaterialInfoOpaqueSubsurfaceEXT` ([subsurface](subsurface.md)) |
| `transmission_color`, `transmission_depth`, `specular_ior` of a glass | `remixapi_MaterialInfoTranslucentEXT` |
| everything below | `remixapi_MaterialOpenPbrEXT` |

## Parameters

Each field is its OpenPBR parameter with OpenPBR's range. The defaults are
OpenPBR's; a zero-initialized struct is not the default surface, so set every
field.

| Field | OpenPBR | Range | Default |
|---|---|---|---|
| `baseWeight` | `base_weight` | 0–1 | 1 |
| `baseDiffuseRoughness` | `base_diffuse_roughness` | 0–1 | 0 |
| `specularWeight` | `specular_weight` | 0–8 | 1 |
| `specularColor` | `specular_color` | 0–1 | 1, 1, 1 |
| `specularIor` | `specular_ior` | 1–3 | 1.5 |
| `specularRoughnessAnisotropy` | `specular_roughness_anisotropy` | 0–1 | 0 |
| `coatWeight` | `coat_weight` | 0–1 | 0 |
| `coatColor` | `coat_color` | 0–1 | 1, 1, 1 |
| `coatRoughness` | `coat_roughness` | 0–1 | 0 |
| `coatIor` | `coat_ior` | 1–3 | 1.6 |
| `coatDarkening` | `coat_darkening` | 0–1 | 1 |
| `fuzzWeight` | `fuzz_weight` | 0–1 | 0 |
| `fuzzColor` | `fuzz_color` | 0–1 | 1, 1, 1 |
| `fuzzRoughness` | `fuzz_roughness` | 0–1 | 0.5 |
| `coatRoughnessAnisotropy` | `coat_roughness_anisotropy` | 0–1 | 0 |
| `tangentRotation` | `geometry_tangent`, turned about the normal | 0–1 turns | 0 |
| `coatTangentRotation` | `geometry_coat_tangent`, turned about the coat's normal | 0–1 turns | 0 |
| `weightTexture` | a map for `coat_weight`, `fuzz_weight` and `base_weight` | a texture, or none | none |
| `tintTexture` | a map for `fuzz_color` and `coat_roughness` | a texture, or none | none |
| `specularTexture` | a map for `specular_color` and `specular_weight` | a texture, or none | none |
| `coatTexture` | a map for `coat_color` and `coat_roughness_anisotropy` | a texture, or none | none |
| `roughnessTexture` | a map for `base_diffuse_roughness`, `fuzz_roughness` and `specular_roughness_anisotropy` | a texture, or none | none |
| `coatNormalTexture` | `geometry_coat_normal` | a normal map, or none | none |
| the material's `tangentTexture` | `geometry_tangent` | a direction map, or none | none |
| `coatTangentTexture` | `geometry_coat_tangent` | a direction map, or none | none |
| `indexTexture` | a map for `specular_ior`, `coat_ior` and `coat_darkening` | a texture, or none | none |
| `transmissionTexture` | a map for `transmission_weight` and `transmission_dispersion_scale` (a glass) | a texture, or none | none |
| `scatterTexture` | a map for `transmission_scatter` (a glass) | a texture, or none | none |

The maps scale fields per texel, and are named and sampled as the material's
other maps are:

| Map | Channel | Scales |
|---|---|---|
| `weightTexture` | red | `coatWeight` (a worn lacquer) |
| | green | `fuzzWeight` (the nap of a cloth in patches) |
| | alpha | `baseWeight` |
| `tintTexture` | colour | `fuzzColor` |
| | alpha | `coatRoughness` |
| `specularTexture` | colour | `specularColor` |
| | alpha | `specularWeight` |
| `coatTexture` | colour | `coatColor` |
| | alpha | `coatRoughnessAnisotropy` |
| `roughnessTexture` | red | `baseDiffuseRoughness` |
| | green | `fuzzRoughness` |
| | blue | `specularRoughnessAnisotropy` |
| `indexTexture` | red | `specularIor` above 1 (a glass: its index above 1) |
| | green | `coatIor` above 1 |
| | blue | `coatDarkening` |
| `transmissionTexture` | red | `transmissionWeight` |
| | green | `transmissionDispersionScale` |
| `scatterTexture` | colour | `transmissionScatter` |

The weight map's blue is not read, so a grey mask does for the coat and the
fuzz at once. A texture without an alpha channel leaves what its alpha would
scale as it is. With a map a field is its ceiling: leave it at 1 (white) for
the map alone to decide. The weight, roughness, index, transmission and
scatter maps are read as data, the tint, specular and coat maps as the colour
their texture's encoding says. An index is scaled above 1: black is an index
of 1 (no reflection of its own), white the field's.

Three maps are directions instead:

- `coatNormalTexture` is the coat's own normal map, read as the material's
  normal map is (its encoding and green). Without one the coat is smooth:
  it lies on the surface's own normal, whatever the base's normal map does
  (OpenPBR's default). For a coat that follows the base's bumps, give the
  base's normal map here too.
- The material's `tangentTexture` (`remixapi_MaterialInfo`) is the tangent's
  direction in the texture's plane: red along U, green along V, a half is
  zero. `tangentRotation` then turns it about the normal, counterclockwise
  seen from outside.
- `coatTangentTexture` is the coat's own tangent, read the same way. Without
  one the coat's anisotropy runs along the base's tangent (as turned by
  `tangentRotation`); `coatTangentRotation` turns either about the coat's
  normal.

With the defaults the surface is the one every PBR material is, with one
difference: its diffuse lobe has its own roughness (`baseDiffuseRoughness`),
where a material without the struct uses the specular roughness for both.

## What is rendered

- **Base.** The diffuse lobe is EON (energy-preserving Oren–Nayar), the model
  OpenPBR specifies, scaled by `baseWeight`. The dielectric reflection's
  strength follows `specularIor` and `specularWeight` and is tinted by
  `specularColor`. A metal reflects `baseWeight` times the base colour head-on,
  times `specularWeight`. A metal's reflection follows OpenPBR's F82-tint
  model: Schlick's curve, less a dip that makes it `specularColor` times
  Schlick's at 82 degrees. (The dip does not follow the coat's attenuation or
  `specularWeight`, and on a part-metal texel it is taken from the mixed
  reflectance.)
  The diffuse lobe under it keeps 1 - F of each light direction, which at flat
  angles on smooth surfaces gives back more light than arrives (1.55 times for
  white at roughness 0.05 and a view cosine of 0.1).
  `rtx.native.pathtrace.diffuseUnderReflection` (0) keeps one less all that the
  reflection takes instead, on every PBR material (1.01 there): more accurate,
  and darker smooth non-metals at flat angles.
- **Anisotropy.** `specularRoughnessAnisotropy` makes the base's reflection
  rougher along the surface's tangent than across it (OpenPBR's alphas: the
  tangent's `r²·sqrt(2 / (1 + (1 - a)²))`, the other `1 - a` times that). The
  tangent is the direction texture U runs in, or the tangent map's, turned by
  `tangentRotation` about the shading normal. The multiple-scattering term
  and what the denoiser is told of the roughness stay the isotropic
  roughness's.
- **Coat.** A second GGX reflection of its own roughness and index over the
  base. What is under it is tinted by `coatColor` (the tint seen head-on,
  deeper where the surface is seen at a grazing angle and the path through
  the coat is longer; the light's own angle is not counted), loses
  what the coat's surface reflects, is darkened by the light the coat returns
  to the base (`coatDarkening`), and has its reflections widened by the coat's
  roughness. The base's index is taken relative to the coat's. Emission is
  tinted by the coat. The coat's reflection is about its own normal
  (`coatNormalTexture`, else the surface's unmapped normal) and has its own
  anisotropy (`coatRoughnessAnisotropy`) along its own tangent; light that
  reaches the coat from below the
  base's horizon is not counted.
- **Fuzz.** A sheen of `fuzzColor` strongest where the surface is seen at a
  grazing angle, taking from the layers under it what it reflects. Its
  strength and its lobe by angle and `fuzzRoughness` are OpenPBR's model
  (Zeltner, Burley and Chiang's sheen, by MaterialX's fits). Its light is
  sampled with the diffuse lobe's cosine, so a fuzz of very low roughness
  (a narrow lobe) is noisier than the rest.

## Glass

On a translucent material (`remixapi_MaterialInfoTranslucentEXT`, one that
transmits) the struct gives the glass a coat and fuzz and OpenPBR's
transmission group. The glass's index is the translucent material's; the
base's diffuse roughness, specular fields and anisotropy are not read.

| Field | OpenPBR | Range | Default |
|---|---|---|---|
| `transmissionWeight` | `transmission_weight` | 0–1 | 1 |
| `baseColor` | `base_color` | 0–1 | 0.8, 0.8, 0.8 |
| `transmissionScatter` | `transmission_scatter` | 0–1 | 0, 0, 0 |
| `transmissionDispersionScale` | `transmission_dispersion_scale` | 0–1 | 0 |
| `transmissionDispersionAbbeNumber` | `transmission_dispersion_abbe_number` | above 0 | 20 |
| `transmissionScatterAnisotropy` | `transmission_scatter_anisotropy` | -1–1 | 0 |

- **Coat and fuzz.** The coat reflects over the glass, whole whatever the
  glass's coverage (as a [thin film](iridescence.md) on glass does), and what
  the glass transmits loses what the coat reflects and is tinted by
  `coatColor`; the fuzz takes its share too. `coatDarkening` is not applied.
  The fuzz's own light is in the surface's diffuse light, which a glass shows
  by its coverage: on a clear glass it is fainter than on an opaque base.
- **Part transmission.** `transmissionWeight` is the share of the surface
  that transmits. The rest is opaque, lit in `baseColor` times `baseWeight`.
- **Scatter.** With a transmittance measurement distance (a body),
  `transmissionScatter` is the body's scattering over that distance; the
  body's extinction is the transmission colour's, or the scattering's where
  that is more. The light a body does not pass is its own light, in two
  parts. Light scattered once is gathered inside the body: at a point along
  the refracted view, from the lights that reach it through the body's
  surface, by the Henyey–Greenstein phase function of
  `transmissionScatterAnisotropy` (above 0 a body glows lit from behind,
  below 0 lit from the front). Light scattered more often is the body's lit
  colour at its surface, the colour light has after many scatterings.
- **Dispersion.** A body's index differs by colour (Cauchy's curve through
  the Abbe number, times the scale): a ray through its surface is bent by
  one colour's index and passes that colour alone. The camera's rays take
  the colours in turn by pixel and frame; a bounce path (a dispersive body
  seen in a mirror, or lighting a wall through it) takes one by chance and
  keeps it, is bent back on its way out and reflects inside the body past
  the critical angle. Over three frames a pixel has all three, so the image needs
  temporal accumulation (TAA, DLSS) and shows colour noise where it has none
  or the view moves fast.
- **Subsurface.** `remixapi_MaterialInfoOpaqueSubsurfaceEXT` beside the
  struct is the subsurface of the share that does not transmit: the front
  surface's direct light is gathered where the profile carries it from, as
  on an opaque material.
- **A thin wall with a thickness** (a measured sheet) has the coat and the
  fuzz over it, passes the transmission weight's share, and is lit in
  `baseColor` by the rest.

The limits:

- The once-scattered light takes half of the front surface's light samples,
  one point a pixel a frame: it is noisier than the surface's own light. The
  phase function is widened by a cosine (the point is lit as a small diffuse
  receiver facing a direction drawn from it), light reaches the point
  through the surface as a shadow ray does (the surface's constant
  transmission, not the depth it crosses), and the split between the two
  parts is a fit, not a simulation. Layers behind the front one, and the
  body seen from inside, are lit at the surface alone.
- A dispersive body bends a bounce path where a body without dispersion lets
  it pass straight; every second dispersive surface on the path counts as a
  way out, which is wrong for a path that starts inside a body or meets an
  open sheet; rays toward lights are never bent, so a body's shadow
  and caustics have no colour fringes.
- Shadows through a glass are by the transmission weight, the coat's
  constant tint and the body's scattering; they read no layer maps.
- A glass's index map scales the reflection everywhere and the bend of the
  camera's rays; where an earlier pass has recorded the body, the recorded
  index is scaled by this texel's.
- A thin wall's coat is not lit by the deferred local-light queue at a
  bounce path's vertices (there it is the plain sheet).
- A glass's subsurface is its front surface's direct light only.

The denoiser's two signals hold the layers as their shape suggests: the coat
is in the specular signal and is sampled as a second specular lobe, the fuzz is
in the diffuse signal.

## Not rendered

- USD captures do not write the layers of an API material.
- Maps for `transmissionScatterAnisotropy` and the Abbe number: constants
  over a surface.

## In USD

A mod authors the layers in either of two ways (`usd/scene.cpp`):

- **On an AperturePBR shader**, as `openremix:openpbr:*` attributes beside its
  `inputs:` ([material extensions in USD](usd-material-extensions.md)):
  `baseWeight`, `baseDiffuseRoughness`, `specularWeight`, `specularColor`,
  `specularIor`, `specularRoughnessAnisotropy`, `coatWeight`, `coatColor`,
  `coatRoughness`, `coatIor`, `coatDarkening`, `fuzzWeight`, `fuzzColor`,
  `fuzzRoughness`, `coatRoughnessAnisotropy`, `tangentRotation`,
  `transmissionWeight`, `baseColor`, `transmissionScatter`,
  `transmissionDispersionScale`, `transmissionDispersionAbbeNumber`,
  `coatTangentRotation`, `transmissionScatterAnisotropy` (floats and
  color3f), `weightTexture`, `tintTexture`, `specularTexture`, `coatTexture`,
  `roughnessTexture`, `coatNormalTexture`, `tangentTexture`,
  `coatTangentTexture`, `indexTexture`, `transmissionTexture`,
  `scatterTexture` (assets). Where any is authored the material is
  an OpenPBR surface, the others at OpenPBR's defaults. On an `over` of a
  captured material they are a part of their own: the game's surface keeps its
  textures and gains the layers.
- **As a MaterialX OpenPBR Surface shader**
  (`info:id = "ND_open_pbr_surface_surfaceshader"`, the material's `mtlx` or
  universal surface): `base_color`, `base_metalness`, `specular_roughness`,
  `geometry_normal`, `emission_color` (constants, or connected to an image
  node, through a normal map node and node graph outputs; other nodes are not
  evaluated and are warned about), `geometry_opacity`, `emission_luminance`
  (taken as the runtime's emissive intensity, which has no unit), the
  `thin_film_*` inputs as the [iridescence](iridescence.md), and the layers
  above under OpenPBR's names (`coat_weight`, ...). An image connected to
  `coat_weight` is the weight map (else one connected to `fuzz_weight`): one
  map holds both, coat in red and fuzz in green, and a warning says so where
  the shader's two weights do not share it. An image connected to
  `fuzz_color` is the tint map, to `specular_color` the specular map, to
  `coat_color` the coat map, to `geometry_coat_normal` the coat's normal map
  and to `geometry_tangent` and `geometry_coat_tangent` the tangent maps
  (read as directions in the texture's plane). Images connected to
  `specular_ior`, `coat_ior` and `coat_darkening` are not read (the index
  map's encoding is OpenRemix's own). The material is opaque, with linear filtering and
  repeating coordinates.
  - **Subsurface** (`subsurface_weight` above 0) is a
    [diffusion profile](subsurface.md): `subsurface_radius` (a length in the
    stage's units) times `subsurface_radius_scale` per channel is how far
    each colour travels, `subsurface_scatter_anisotropy` the scattering's
    direction, `subsurface_weight` the share of the diffuse light that
    scatters. `subsurface_color` is the surface's colour: a connected image
    replaces the albedo; a constant takes the base colour's place by the
    weight, where no image gives the albedo.
  - **Transmission** (`transmission_weight` above 0) makes the material a
    translucent one instead, an OpenPBR [glass](#glass): `specular_ior` its
    index, `transmission_color` the colour light has after
    `transmission_depth` (without a depth, after one unit),
    `geometry_thin_walled` a thin wall, and the weight, `base_color`,
    `transmission_scatter` and its anisotropy, the dispersion, the
    subsurface and the coat and fuzz as the glass's layers. An image
    connected to `transmission_weight` is the transmission map and one
    connected to `transmission_scatter` the scatter map, their constants
    then 1.

Values outside the struct's ranges are clamped.

## In the editor

The material editor (the Textures tab, a selected material) has a "Layers
(OpenPBR)" section: "Override layers" gives a material the layers, over its
own textures, and its sliders are the struct's fields; a translucent material
shows the transmission fields too. The override
is saved with the mod's other material overrides, as the `openremix:openpbr:*`
attributes above (`usd/material_overrides_usd.cpp`).

A translucent material with the layers overridden also has the "Subsurface"
section.

The fields under "Maps" (weight, tint, specular, coat, roughness, coat
normal, tangent, coat tangent and index; on a translucent material also
transmission and scatter) take a file's full path, or `0x` and the hash of a texture the
game uploaded, applied on Enter. A file beside or
below the mod is saved relative to it. An empty field, or a file that cannot
be read, leaves the material's own map.

## Implementation

`scene::Material::openPbr` holds the parameters; `frame_tables.h` `layerFields`
packs them into each surface's record (`TraceSurface::layers`, twenty words).

The path tracer's stages compile with every function inlined, and the BRDF
is evaluated at dozens of places in the largest (41 in `localTemporal`): code
added there multiplies. So the layers are resolved where a hit is made
(`pathtrace.comp` `surfaceHit`, with the equations of `openpbr.glsl`, reading
the maps once), into the hit:

- `hit.color`: the base colour as the coat passes it and the fuzz leaves it;
- `hit.metal` (w 2): the whole reflectance at normal incidence, likewise;
- `hit.rm.x`: the specular roughness as the coat widens it;
- `hit.sheen`: the fuzz's reflection;
- `hit.coat`, `hit.coatN`, `hit.coatT`: the coat's weight, roughness,
  reflectance and anisotropy, its normal and its tangent;
- `hit.specularColor`, `hit.shape` (the diffuse roughness, the fuzz's, the
  anisotropy), `hit.tangent`;
- `hit.layers`: the surface's index, for the glass's fields.

Alpha paint over the surface (a decal) takes the place of `hit.metal`, the
grazing tint, a thin film and subsurface scattering by as much as it covers
(`paintedReceiver`). The coat and the fuzz stay, as if the paint lay under
them: a sticker on top of a clear coat still shines like the coat. The raster
G-buffer holds none of these fields, so a painted pixel whose surface has any
of them is traced again wherever it is read, as an unpainted one is
(`replaceMirror`, `tracedMaterial`).

A surface seen in a mirror, through glass or on a screen takes the pixel over
(primary surface replacement), and the camera's own ray does not lead to it.
For one with such fields the replacement leaves its triangle, its barycentrics
and how much paint covers it in the pixel's displacement record
(`storeReplaced`, `primaryRelief`: no new memory). Where the pixel is read,
`closest()` takes that triangle in place of its query, and `replacedMaterial`
adds the missing fields to what the G-buffer holds; no ray is traced. An item
of the queue of reflections off glass (`PsrShadeItem`) carries the triangle in
the place of the metal colour. Not kept: the thin film of paint on such a
surface, and in a reflection off glass the material under paint and
subsurface scattering. The Metal backend has no displacement record and keeps
what its G-buffer holds.

`brdf.glsl` `materialLobes` then adds only the diffuse roughness, the grazing
tint and the coat's lobe (in the coat's own frame, `coatBasis`), without
reading the record; `coatShare` splits the specular samples between the
base's lobe and the coat's. The wavefront's deferred local-light kernel keeps
these fields in its vertex record (`wavefrontLocalVertex`: plane 4 and an
eighth plane).

A glass's fields are in the hit too: `hit.glass` (the body's transmission
colour and the share that transmits), `hit.under` (what the coat and fuzz
pass), `hit.optic` (the index's spread by wavelength and the index map's
scale) and `hit.scatter`. The composition (`thickSheet` and the sheets'
transmission), the bounce paths and the cache's update paths apply them
through `glassWeight`, `glassCover`, `glassColor` and `glassUnder`;
`dispersedIndex` is the index a ray is bent by, a path remembering that it
passes one colour (`PathState::dispersed`). `glassLitPoint` moves the point a
glass's own light is gathered at into a scattering body, or to where its
subsurface profile picks, for the sheet lighting pass and the composition.
The denoiser's specular albedo guide and the lobe split count the coat's
reflection (`guideSpecularAlbedo`, `brdf.glsl` `diffuseShare`).
`tests/pathtrace/openpbr.cpp` compiles `openpbr.glsl` as C++ to check the
equations; `tests/pathtrace/openpbr_render.cpp` renders each layer.
