# Material extensions in USD

OpenRemix's material extensions (`remix_native_ext.h`) can be authored in a USD mod
or capture as `openremix:*` attributes on a material's shader prim, beside its
AperturePBR `inputs:`. Like `openremix:iridescence:*` ([iridescence](iridescence.md)),
they sit outside the MDL inputs, so MDL compilation in the RTX Remix Toolkit ignores
them. The loader (`usd/scene.cpp` `material_json`) reads an extension only where its
attributes are authored, and submits it (`usd/submission.cpp`) with its values clamped
to the ranges the runtime accepts.

Where the runtime would refuse an extension beside another (a gradient map with a thin
film, fog on a thin wall), the loader leaves the extension out and adds a warning to the
scene's warnings; the material itself still loads.

## Opaque materials

| Extension | Attribute | Type | Default |
| --- | --- | --- | --- |
| `MaterialMetalColorEXT`: the colour metal reflects, in place of the albedo | `openremix:metal:color` | color3f | (1, 1, 1) |
| `MaterialPbrRemapEXT`: how roughness map texels become roughness | `openremix:remap:roughness:channel` (0 red, 1 green, 2 blue, 3 alpha), `…:invert`, `…:curve` (0 linear, 1 Blinn-Phong exponent), `…:exponent` (0–15), `…:bias`, `…:scale` | int, bool, int, float, float, float | 0, false, 0, 1, 0, 1 |
| the same for the metallic map | `openremix:remap:metallic:*` | as above | as above |
| `MaterialOpenPbrEXT`: OpenPBR's base, specular, coat and fuzz layers, and a glass's transmission ([OpenPBR](openpbr.md)) | `openremix:openpbr:baseWeight`, `…:coatWeight`, `…:fuzzColor`, `…:weightTexture`, `…:tintTexture`, … (the struct's fields) | float, color3f, asset | OpenPBR's |
| `MaterialPbrBlurEXT`: the finest roughness mip read (0–15) | `openremix:roughness:blurLod` | float | 0 |
| `MaterialInfoPaintFinishEXT`: as multiplicative paint, its roughness and metalness replace its receiver's | `openremix:paint:finish` | bool | false |
| `MaterialDirectSpecularEXT`: analytic direct highlights in Forward+ | `openremix:directSpecular` | bool | true |
| `MaterialBlendModulationEXT`: a mask shaping a blended sheet's coverage edge | `openremix:blendModulation:mask`, `…:uRow`, `…:vRow` (the mask coordinates' rows of (u, v, 1)) | asset, float3, float3 | none, (1, 0, 0), (0, 1, 0) |
| `MaterialGradientMapEXT`: gradient-mapped albedo, as Source's Infected shader | `openremix:gradient:texture`, `…:detailTexture`, `…:burnTexture`, `…:skinRow`, `…:clothRow`, `…:spriteOffset`, `…:detailU`, `…:detailV`, `…:bloodColor`, `…:bloodRange`, `…:burnStrength` | asset ×3, float ×2, float2 ×3, color3f, float2, float | none, 0.25, 0.75, (0, 0), (1, 0), (0, 1), (0.5, 0, 0), (0, 1), 0 |

A gradient map or blend modulation is not read with a thin film (`inputs:enable_thin_film`),
and blend modulation not with a gradient map. `bloodRange` must rise.

## Translucent materials

| Extension | Attribute | Type | Default |
| --- | --- | --- | --- |
| `MaterialTranslucentFogEXT`: what lies behind fades into the body's colour with depth, as Source's water fog | `openremix:fog:start`, `openremix:fog:end` (world units), `openremix:fog:refractTint` | float, float, color3f | 0, —, (1, 1, 1) |
| `MaterialTransmittanceScrollEXT`: the transmittance map scrolls, UV units per second | `openremix:transmittance:scroll` | float2 | (0, 0) |

Opaque and translucent materials both read hex tiling, which hides the repetition of a
tiled texture ([hex tiling](hex-tiling.md)):

| Extension | Attribute | Type | Default |
| --- | --- | --- | --- |
| `MaterialHexTilingEXT` | `openremix:hexTiling:cellSize` (repeats of the texture; switches it on), `…:blendSharpness`, `…:heightInfluence`, `…:rotate` | float, float, float, bool | 0 (off), 16, 32, false |

Fog needs a body: `inputs:thin_walled` off and a measurement distance above zero, no thin
film, and `fog:end` above zero and above `fog:start`. Scrolling needs a thin wall with a
thickness and a measurement distance above zero.

Not read from USD: normal scrolling (`MaterialNormalScrollEXT`) and flow (`MaterialNormalFlowEXT`) need the packed Source
water normal encoding, and the portal rim and SolidEnergy extensions are Portal 2's.
