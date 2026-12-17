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
| `coatRoughnessAnisotropy` | `coat_roughness_anisotropy` | 0�1 | 0 |
| `tangentRotation` | `geometry_tangent`, turned about the normal | 0�1 turns | 0 |
| `weightTexture` | a map for `coat_weight`, `fuzz_weight` and `base_weight` | a texture, or none | none |
| `tintTexture` | a map for `fuzz_color` and `coat_roughness` | a texture, or none | none |
| `specularTexture` | a map for `specular_color` and `specular_weight` | a texture, or none | none |
| `coatTexture` | a map for `coat_color` and `coat_roughness_anisotropy` | a texture, or none | none |
| `roughnessTexture` | a map for `base_diffuse_roughness`, `fuzz_roughness` and `specular_roughness_anisotropy` | a texture, or none | none |
| `coatNormalTexture` | `geometry_coat_normal` | a normal map, or none | none |
| the material's `tangentTexture` | `geometry_tangent` | a direction map, or none | none |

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

The weight map's blue is not read, so a grey mask does for the coat and the
fuzz at once. A texture without an alpha channel leaves what its alpha would
scale as it is. With a map a field is its ceiling: leave it at 1 (white) for
the map alone to decide. The weight and roughness maps are read as data, the
tint, specular and coat maps as the colour their texture's encoding says.

Two maps are directions instead:

- `coatNormalTexture` is the coat's own normal map (tangent space, red and
  green about a half, its green flipped where the material's normal map's
  is). Without one the coat lies on the base's normal, the normal map's
  included. (OpenPBR's default is the unmapped normal: a smooth coat over a
  bumpy base needs a flat coat normal map here.)
- The material's `tangentTexture` (`remixapi_MaterialInfo`) is the tangent's
  direction in the texture's plane: red along U, green along V, a half is
  zero. `tangentRotation` then turns it about the normal, counterclockwise
  seen from outside. The coat's anisotropy runs along the same tangent
  (`geometry_coat_tangent` is not a parameter of its own).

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
  (`coatNormalTexture`) and has its own anisotropy
  (`coatRoughnessAnisotropy`); light that reaches the coat from below the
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
| `transmissionWeight` | `transmission_weight` | 0�1 | 1 |
| `baseColor` | `base_color` | 0�1 | 0.8, 0.8, 0.8 |
| `transmissionScatter` | `transmission_scatter` | 0�1 | 0, 0, 0 |
| `transmissionDispersionScale` | `transmission_dispersion_scale` | 0�1 | 0 |
| `transmissionDispersionAbbeNumber` | `transmission_dispersion_abbe_number` | above 0 | 20 |

- **Coat and fuzz.** The coat reflects over the glass, whole whatever the
  glass's coverage (as a [thin film](iridescence.md) on glass does), and what
  the glass transmits loses what the coat reflects and is tinted by
  `coatColor`; the fuzz takes its share too. `coatDarkening` is not applied.
  The fuzz's own light is in the surface's diffuse light, which a glass shows
  by its coverage: on a clear glass it is fainter than on an opaque base.
- **Part transmission.** `transmissionWeight` is the share of the surface
  that transmits. The rest is opaque, lit in `baseColor` times `baseWeight`.
- **Scatter.** With a transmittance measurement distance (a body),
  `transmissionScatter` is the body's scattering over that distance. The
  light a body does not pass is shown as the body's own lit colour, here the
  colour light has after many scatterings in it; the body's extinction is the
  transmission colour's, or the scattering's where that is more. Light is
  not carried through the body from one point to another, and
  `transmission_scatter_anisotropy` has no effect.
- **Dispersion.** A body's index differs by colour (Cauchy's curve through
  the Abbe number, times the scale): the camera's ray through its surface is
  bent by one colour's index a frame, the pixels and the frames taking turns,
  and passes that colour alone. Over three frames a pixel has all three, so
  the image needs temporal accumulation (TAA, DLSS) and shows colour noise
  where it has none or the view moves fast. Only what the camera sees
  through the body is dispersed: bounce and shadow rays pass a body unbent,
  as they do without dispersion.

With part transmission or scatter the body's transmission colour is the
material's constant (a transmittance texture is not read), and with both the
opaque share and the scattered light are shown as one lit colour, mixed by
the weight. Shadows through a glass are by the transmission weight and the
coat's constant tint; they read no layer maps. A thin wall with a thickness
(a measured sheet) renders none of this.

The denoiser's two signals hold the layers as their shape suggests: the coat
is in the specular signal and is sampled as a second specular lobe, the fuzz is
in the diffuse signal.

## Not rendered

- `geometry_coat_tangent` as its own direction (the coat's anisotropy runs
  along `geometry_tangent`), and a default coat normal that ignores the
  base's normal map.
- Maps for `coatIor`, `specularIor`, `coatDarkening` and the transmission
  fields: these are constants over a surface.
- A coat's reflection is not counted where the path tracer estimates how
  specular a surface is (the denoiser's lobe split and guides use the base's
  reflectance).
- Subsurface on a glass, layers on a thin wall with a thickness, and
  `transmission_scatter_anisotropy` ([above](#glass)).
- USD captures do not write the layers of an API material.

## In USD

A mod authors the layers in either of two ways (`usd/scene.cpp`):

- **On an AperturePBR shader**, as `openremix:openpbr:*` attributes beside its
  `inputs:` ([material extensions in USD](usd-material-extensions.md)):
  `baseWeight`, `baseDiffuseRoughness`, `specularWeight`, `specularColor`,
  `specularIor`, `specularRoughnessAnisotropy`, `coatWeight`, `coatColor`,
  `coatRoughness`, `coatIor`, `coatDarkening`, `fuzzWeight`, `fuzzColor`,
  `fuzzRoughness`, `coatRoughnessAnisotropy`, `tangentRotation`,
  `transmissionWeight`, `baseColor`, `transmissionScatter`,
  `transmissionDispersionScale`, `transmissionDispersionAbbeNumber` (floats
  and color3f), `weightTexture`, `tintTexture`, `specularTexture`,
  `coatTexture`, `roughnessTexture`, `coatNormalTexture`, `tangentTexture`
  (assets). Where any is authored the material is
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
  and to `geometry_tangent` the tangent map (read as a direction in the
  texture's plane). The material is opaque, with linear filtering and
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
    `transmission_scatter`, the dispersion and the coat and fuzz as the
    glass's layers. Its subsurface and `transmission_scatter_anisotropy` are
    warned about and not rendered, as are the layers of a thin wall.

Values outside the struct's ranges are clamped.

## In the editor

The material editor (the Textures tab, a selected material) has a "Layers
(OpenPBR)" section: "Override layers" gives a material the layers, over its
own textures, and its sliders are the struct's fields; a translucent material
shows the transmission fields too. The override
is saved with the mod's other material overrides, as the `openremix:openpbr:*`
attributes above (`usd/material_overrides_usd.cpp`).

The fields under "Maps" (weight, tint, specular, coat, roughness, coat normal
and tangent) take a file's full path, or `0x` and the hash of a texture the
game uploaded, applied on Enter. A file beside or
below the mod is saved relative to it. An empty field, or a file that cannot
be read, leaves the material's own map.

## Implementation

`scene::Material::openPbr` holds the parameters; `frame_tables.h` `layerFields`
packs them into each surface's record (`TraceSurface::layers`, sixteen words).

The path tracer's stages compile with every function inlined, and the BRDF
is evaluated at dozens of places in the largest (41 in `localTemporal`): code
added there multiplies. So the layers are resolved where a hit is made
(`pathtrace.comp` `surfaceHit`, with the equations of `openpbr.glsl`, reading
the maps once), into the hit:

- `hit.color`: the base colour as the coat passes it and the fuzz leaves it;
- `hit.metal` (w 2): the whole reflectance at normal incidence, likewise;
- `hit.rm.x`: the specular roughness as the coat widens it;
- `hit.sheen`: the fuzz's reflection;
- `hit.coat`, `hit.coatN`: the coat's weight, roughness, reflectance and
  anisotropy, and its normal;
- `hit.specularColor`, `hit.shape` (the diffuse roughness, the fuzz's, the
  anisotropy), `hit.tangent`;
- `hit.layers`: the surface's index, for the glass's fields.

`brdf.glsl` `materialLobes` then adds only the diffuse roughness, the grazing
tint and the coat's lobe (in the coat's own frame, `coatBasis`), without
reading the record; `coatShare` splits the specular samples between the
base's lobe and the coat's. The wavefront's deferred local-light kernel keeps
these fields in its vertex record (`wavefrontLocalVertex`: plane 4 and an
eighth plane).

A glass's layers are left in the hit as a depth (`hit.sheetDepth`,
`glassUnder`) that the composition (`thickSheet` and the thin sheet's
transmission), the bounce paths and the cache's update paths apply to what
passes; `glassWeight`, `glassCover` and `glassColor` read the transmission
weight and colours from the record, `dispersedIndex` the index a camera ray
is bent by.
`tests/pathtrace/openpbr.cpp` compiles `openpbr.glsl` as C++ to check the
equations; `tests/pathtrace/openpbr_render.cpp` renders each layer.
