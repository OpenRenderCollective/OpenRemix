# Textures from a Direct3D 11 host

`remixapi_CreateTexture` takes texels from main memory. A Direct3D 11 game often
no longer has them there: its textures are in the card's memory, made immutable
or filled by a streaming system, and reading them back costs a copy to main
memory, a wait and a second upload. The texture link copies them on the card.

Windows (Wine and Proton included), Vulkan. The API is
`public/include/remix/remix_texture_link_ext.h`; its functions are looked up with
`GetProcAddress`. Elsewhere they answer `FEATURE_UNAVAILABLE`. Direct3D 11 is the
only host API so far; `handleType` leaves room for others (see "Other graphics
APIs" in `raw-light.md`, and "Versions of the structures" there).

## When to use it

| The texels | Use |
|---|---|
| are still in memory: the game's file, an upload that can be watched | `CreateTexture`. It sees the texels, so it knows cutouts, average colours and where a height map is flat. |
| are only on the card: a texture made before the host was loaded, or by code that cannot be watched | the texture link |
| change on the card: a screen in the scene, a map, a menu drawn by the game | the texture link, with `UpdateLinkedTexture` |

## How it works

A game's texture cannot be opened by another API as it is: sharing must be asked
for when a texture is made, and Direct3D 11 does not share block compressed ones
at all. So the host makes one small surface that is shared, and copies through
it. A texel of the surface holds a 4x4 block of a compressed texture:

| Textures | Surface |
|---|---|
| BC3, BC5, BC6H, BC7 | `R32G32B32A32_UINT` |
| BC1, BC4 | `R16G16B16A16_UINT`, or `R16G16B16A16_FLOAT` where the driver shares no integer formats |
| RGBA16F | `R16G16B16A16_FLOAT` |
| RGBA8 and BGRA8, sRGB or not | `R8G8B8A8_UNORM`, `B8G8R8A8_UNORM` |

A 2048 x 2048 BC7 texture needs 512 x 512 texels, and its smaller mips a column
of 256 x 513 beside them: 768 x 516 holds the whole chain (6 MiB).

```cpp
// at startup: remixapi_StartupAdapterEXT (remix_external_ext.h) with the game's card

// once
remixapi_TextureLinkInfoEXT info{sizeof(info), 768, 516, REMIXAPI_TEXTURE_LINK_R32G32B32A32_UINT_EXT,
                                 surfaceHandle, fenceHandle};
memcpy(info.adapterLuid, &desc.AdapterLuid, 8);
openTextureLink(&info, &link);

// each texture
if (value)
  context->Wait(fence, value);               // the card waits for the last copy
remixapi_TextureLinkRegionEXT regions[16];
for (UINT mip = 0, x = 0, y = 0; mip < mips; ++mip) {
  regions[mip] = {mip, x, y};
  context->CopySubresourceRegion(surface, 0, x, y, 0, texture, mip, nullptr);
  const UINT blocks = std::max(1u, ((height >> mip) + 3) / 4);
  if (mip)
    y += blocks;                             // the small ones below each other
  else
    x = (width + 3) / 4;                     // beside level 0
}
context->Signal(fence, ++value);
context->Flush();                            // or the signal never arrives
remixapi_TextureLinkCopyEXT copy{sizeof(copy), mips, regions, value, value + 1, {.4f, .4f, .4f, 1}};
++value;
remixapi_LinkedTextureInfoEXT texture{sizeof(texture), hash, REMIXAPI_FORMAT_BC7_SRGB, width, height, mips, opaque};
if (createLinkedTexture(link, &texture, &copy, &handle) != REMIXAPI_ERROR_CODE_SUCCESS)
  --value;                                   // nothing was sent
```

The handle and the hash work as those of `CreateTexture`: materials name the
texture by its hash (`0x...`), and `DestroyTexture` releases it. Once the call
has returned the game may do what it likes with its own texture.

One surface carries one call at a time; the next one waits on the card. Two or
three links let the game's queue and the renderer's overlap while an area loads.

## What the renderer does not know

It never sees the texels on the processor. So:

- **Alpha.** The host says whether a texture is opaque. If it is not, and its
  material tests or blends alpha, every hit is tested: no cutout detection for
  blended leaves and no opacity micromaps, as for dynamic textures.
- **Emission.** A glowing surface lights the scene by the `average` the host
  gives, the same over the whole texture. Zero lights nothing.
- **Height maps.** The maps that speed up displacement are made from texels on
  the processor; a linked height map does without, as a dynamic one does. Give
  those through `CreateTexture`.
- USD captures leave such a texture out.

## Memory

The renderer keeps its own copy of each texture at the full size given, in
blocks of 64 MiB that several textures share. It does not drop large mips when
memory is short, as it does for its own uploads: give fewer levels instead. A
link keeps a buffer of its surface's size.

## When something goes wrong

The log says why, behind "OpenRemix texture link:". `OpenTextureLink` answers
`FEATURE_UNAVAILABLE` when the driver cannot open such a surface or fence, or
when the host draws on another graphics card. A host then reads the texture
back and uses `CreateTexture`.

A host that names a value and never signals it holds up the renderer's queue.
Shutting down waits a second for it, then goes on and says so in the log.

## How it runs

`runtime/external_image.cpp`, which the raw light output (`raw-light.md`) uses
too, opens the surface as an image with memory of its own (`D3D11_TEXTURE_BIT`)
and the fence as a timeline semaphore (`D3D12_FENCE_BIT`). The rest is in
`runtime/texture_link.cpp`. A call is one submission to the renderer's queue, between two frames: it waits
for `waitValue`, takes the surface from the external queue family, copies it to
a buffer and from there into the texture's image, hands it back and signals
`signalValue`. Frames sent before it have finished reading a texture that is
updated; frames after it see the new texels.

Without a link open nothing is recorded and no memory is used. The two Vulkan
extensions and timeline semaphores are enabled at startup wherever the driver
has them.
