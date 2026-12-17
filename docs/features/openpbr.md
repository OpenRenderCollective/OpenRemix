# OpenPBR Surface

[OpenPBR Surface](https://academysoftwarefoundation.github.io/OpenPBR/) (Academy
Software Foundation, specification 1.1) describes a surface as a stack of
layers: a base that is a metal or a dielectric over a diffuse or scattering
body, a clear coat over it, and fuzz over that. The path tracer shades a
material as an OpenPBR surface when it carries `remixapi_MaterialOpenPbrEXT`.
Forward+ and the raster backend shade the material as they do without it.

An OpenPBR material is an ordinary opaque material with more parameters: what
OpenRemix already has a field for keeps that field, and the struct holds the
rest.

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
| `weightTexture` | a map for `coat_weight`, `fuzz_weight` and `base_weight` | a texture, or none | none |
| `tintTexture` | a map for `fuzz_color` and `coat_roughness` | a texture, or none | none |

The two maps scale fields per texel, and are named and sampled as the
material's other maps are:

| Map | Channel | Scales |
|---|---|---|
| `weightTexture` | red | `coatWeight` (a worn lacquer) |
| | green | `fuzzWeight` (the nap of a cloth in patches) |
| | alpha | `baseWeight` |
| `tintTexture` | colour | `fuzzColor` |
| | alpha | `coatRoughness` |

The weight map's blue is not read, so a grey mask does for the coat and the
fuzz at once. A texture without an alpha channel leaves what its alpha would
scale as it is. With a map a field is its ceiling: leave it at 1 (white) for
the map alone to decide. The weight map is read as data, the tint map as the
colour its texture's encoding says.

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
  tangent is the direction texture U runs in, about the shading normal; there
  is no `geometry_tangent` input. The multiple-scattering term and what the
  denoiser is told of the roughness stay the isotropic roughness's.
- **Coat.** A second GGX reflection of its own roughness and index over the
  base. What is under it is tinted by `coatColor` (the tint seen head-on,
  deeper where the surface is seen at a grazing angle and the path through
  the coat is longer; the light's own angle is not counted), loses
  what the coat's surface reflects, is darkened by the light the coat returns
  to the base (`coatDarkening`), and has its reflections widened by the coat's
  roughness. The base's index is taken relative to the coat's. Emission is
  tinted by the coat.
- **Fuzz.** A sheen of `fuzzColor` strongest where the surface is seen at a
  grazing angle, taking from the layers under it what it reflects. Its
  strength and its lobe by angle and `fuzzRoughness` are OpenPBR's model
  (Zeltner, Burley and Chiang's sheen, by MaterialX's fits). Its light is
  sampled with the diffuse lobe's cosine, so a fuzz of very low roughness
  (a narrow lobe) is noisier than the rest.

The denoiser's two signals hold the layers as their shape suggests: the coat
is in the specular signal and is sampled as a second specular lobe, the fuzz is
in the diffuse signal.

## Not rendered

- The coat and the fuzz lie on the material's shading normal: there is no
  `geometry_coat_normal`, and no `coat_roughness_anisotropy`.
- But for what the two maps scale, the struct's fields are constants over a
  surface: there are no maps for the specular weight and colour, the coat's
  colour, the anisotropy or the diffuse and fuzz roughnesses.
- The transmission group. Translucent materials
  (`remixapi_MaterialInfoTranslucentEXT`) are not OpenPBR surfaces, and the
  struct is invalid on them.
- A coat's reflection is not counted where the path tracer estimates how
  specular a surface is (the denoiser's lobe split and guides use the base's
  reflectance).
- A surface part transmissive (`transmission_weight` between 0 and 1), and
  layers on a transmissive one.
- USD captures do not write the layers of an API material.

## In USD

A mod authors the layers in either of two ways (`usd/scene.cpp`):

- **On an AperturePBR shader**, as `openremix:openpbr:*` attributes beside its
  `inputs:` ([material extensions in USD](usd-material-extensions.md)):
  `baseWeight`, `baseDiffuseRoughness`, `specularWeight`, `specularColor`,
  `specularIor`, `specularRoughnessAnisotropy`, `coatWeight`, `coatColor`,
  `coatRoughness`, `coatIor`, `coatDarkening`, `fuzzWeight`, `fuzzColor`,
  `fuzzRoughness` (floats and color3f), `weightTexture`, `tintTexture` (assets). Where any is authored the material is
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
  `fuzz_color` is the tint map. The material is opaque, with linear filtering
  and repeating coordinates.
  - **Subsurface** (`subsurface_weight` above 0) is a
    [diffusion profile](subsurface.md): `subsurface_radius` (a length in the
    stage's units) times `subsurface_radius_scale` per channel is how far
    each colour travels, `subsurface_scatter_anisotropy` the scattering's
    direction, `subsurface_weight` the share of the diffuse light that
    scatters. `subsurface_color` is the surface's colour: a connected image
    replaces the albedo; a constant takes the base colour's place by the
    weight, where no image gives the albedo.
  - **Transmission** (`transmission_weight` of a half or more) makes the
    material a translucent one instead: `specular_ior` its index,
    `transmission_color` the colour light has after `transmission_depth`
    (without a depth, after one unit), `geometry_thin_walled` a thin wall. A
    weight between 0 and 1 is warned about and rounded. Such a surface has no
    coat, fuzz or subsurface, and `transmission_scatter` and
    `transmission_dispersion_*` are not rendered (warned about).

Values outside the struct's ranges are clamped.

## In the editor

The material editor (the Textures tab, a selected material) has a "Layers
(OpenPBR)" section: "Override layers" gives an opaque material the layers,
over its own textures, and its sliders are the struct's fields. The override
is saved with the mod's other material overrides, as the `openremix:openpbr:*`
attributes above (`usd/material_overrides_usd.cpp`).

"Weight map" and "Tint map" under "Maps" take a file's full path, or `0x` and
the hash of a texture the game uploaded, applied on Enter. A file beside or
below the mod is saved relative to it. An empty field, or a file that cannot
be read, leaves the material's own map.

## Implementation

`scene::Material::openPbr` holds the parameters; `frame_tables.h` `layerFields`
packs them into each surface's record (`TraceSurface::layers`, eight words).

The path tracer's stages compile with every function inlined, and the BRDF
is evaluated at dozens of places in the largest (41 in `localTemporal`): code
added there multiplies. So the layers are resolved where a hit is made (`pathtrace.comp` `surfaceHit`,
with the equations of `openpbr.glsl`), into fields a hit already carries:

- `hit.color`: the base colour as the coat passes it and the fuzz leaves it;
- `hit.metal` (w 2): the whole reflectance at normal incidence, likewise;
- `hit.rm.x`: the specular roughness as the coat widens it;
- `hit.sheen`: the fuzz's reflection;
- `hit.tangent`: the anisotropy's tangent, its length the anisotropy;
- `hit.mask`, `hit.fuzzTint`: the maps' texels (the coat's weight and roughness, the fuzz's colour times its
  weight), read once at the hit;
- `hit.layers`: the surface's index, for what remains.

`brdf.glsl` `materialLobes` then adds only the diffuse roughness, the grazing
tint and the coat's lobe, reading one word of the record; `coatShare` splits
the specular samples between the base's lobe and the coat's.
`tests/pathtrace/openpbr.cpp` compiles `openpbr.glsl` as C++ to check the
equations; `tests/pathtrace/openpbr_render.cpp` renders each layer.
