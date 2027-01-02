# Raw light for a Direct3D 11 host

A game that renders with Direct3D 11 can take OpenRemix's path traced picture
as linear light, before exposure, bloom and tone mapping, and run its own
effects (bloom, colour grading, lens effects, HUD) on top of it. The game makes
the textures and a fence; OpenRemix writes a colour and a depth picture into
them each frame, on the graphics card, without a copy through memory.

Windows (Wine and Proton included), Vulkan, path tracing backend. The API is
`public/include/remix/remix_raw_light_ext.h`; its functions are looked up with
`GetProcAddress`. Elsewhere they answer `FEATURE_UNAVAILABLE`.

## Versions of the structures

Every structure begins with `structSize`. New fields are only added at the end,
and zero keeps what was before them, so a host built against an older header
keeps working: what its structure lacks counts as zero, and an answer is written
no further than its size. The renderer does this with `api/sized.h`. Of a newer
host's longer structure it reads the part it knows.

## Other graphics APIs

Direct3D 11 is the only one so far. Every structure with handles has a
`handleType` (`remix_external_ext.h`); 0 is Direct3D 11, and any other value is
refused with `FEATURE_UNAVAILABLE` and a message. Direct3D 12 and Vulkan hosts
are not supported yet; they would get values of their own, without a change to
hosts that exist. The same holds for the texture link (`texture-link.md`).

A Vulkan or OpenGL host can have OpenRemix's finished picture today, with its
tone mapping: `remixapi_EditorConfigureSharedFrame` (`remix_editor_ext.h`).
There OpenRemix makes the image and hands out its handle.

## How a host uses it

1. **Startup.** Chain `remixapi_StartupAdapterEXT` (`remix_external_ext.h`) with the
   LUID of the game's graphics card (`DXGI_ADAPTER_DESC::AdapterLuid`): both must
   use the same one. A host that knows its card by Vulkan's `deviceUUID` gives
   that instead.
2. **The output.** `remixapi_ConfigureRawLightEXT` takes the NT handles of the
   textures and of the fence, their size and how the game stores depth. Call it
   again after a resize, or with null to switch off.

   | | Format | |
   |---|---|---|
   | Colour | `R16G16B16A16_FLOAT` | |
   | Depth (optional) | `R32_FLOAT` | |
   | Both | one mip, one sample | `BIND_RENDER_TARGET`, `BIND_SHADER_RESOURCE`, `MISC_SHARED`, `MISC_SHARED_NTHANDLE` |
   | Fence | `ID3D11Fence` | `D3D11_FENCE_FLAG_SHARED` |

3. **Each frame**, with a counter that only rises:

   ```cpp
   context->Signal(fence, ++value);  // done with the last picture
   context->Flush();                 // or the signal never arrives
   remixapi_RawLightFrameEXT frame{sizeof(frame), value, value + 1, nullptr};
   ++value;
   setRawLightFrame(&frame);
   remix.Present(nullptr);
   context->Wait(fence, value);      // the card waits, not the processor
   // read the textures, draw the game's effects, present the game's window
   ```

`remixapi_GetRawLightStatusEXT` says whether it is on, which frame was the last
with a picture, the colour's scale, and in plain words why there is none. The
same reasons are in the log, behind "OpenRemix raw light:".

`tests/runtime/raw_light_d3d11.cpp` is a complete small host.

## The colour

Taken in `recordFrame` right after `PathTracer::prepare`: denoised, upscaled to
display size, fog and haze included, motion blur too when it is on. Exposure,
bloom, grading and tone mapping come later, in the composite's shaders, and are
not in it.

- Linear light, BT.709 primaries, in the units of the lights and emission the
  host gave: a surface that emits 15 reads 15. There is no pre-exposure, so
  nothing has to be divided out.
- `colorScale` (default 1) multiplies it before it is stored, for scenes whose
  light passes 65504, the largest value of the format. Scene light = texture x
  `sceneLightPerValue` (1 / `colorScale`).
- `exposure` in the status is what OpenRemix's own tone mapping would multiply
  by, as a hint for a host without a meter of its own.
- Alpha is 1. Values are never negative, infinite or NaN.
- Textures of another size than OpenRemix's picture get it resized (bilinear).
  Without a window the two always match.

## The depth

Written in the game's convention, whatever planes the camera given to OpenRemix
has. Three ways to say it (`remixapi_RawLightDepthEXT`):

- the near and far plane, reversed or not, far plane 0 for infinite;
- the projection matrix (or view-projection), Direct3D layout;
- the distance along the view direction itself.

Each frame can bring its own, for a game that moves its planes. Pixels that hit
nothing hold the far value (0 when reversed, else 1; the far plane for view
distance). It is the depth of the first surface, unjittered, at the nearest
pixel, not filtered.

## Windows

| Mode | |
|---|---|
| OpenRemix without a window | `remixapi_EditorStartupEXT` with `headless`. The game keeps its window and its swapchain, and the output sets the picture's size. The one to use inside a game. |
| OpenRemix with a window of its own | The finished picture there, the raw one in the textures. It must be a second window: a window cannot have both a Direct3D and a Vulkan swapchain. |

Without a window OpenRemix has no developer panel (unless the host lends it a
window, `remixapi_EditorHostWindowEXT`), no low latency mode, no frame
generation and no asynchronous presentation. With a window, generated frames do
not reach the textures.

## When there is no picture

The fence is signalled for every frame `SetRawLightFrameEXT` accepted, also when
the renderer is still loading, the window is minimised or `Present` fails, so
the game does not hang; the textures keep what they held, and `writtenValue`
stays behind. After a lost device the host must stop waiting. The raster and
Forward+ backends draw no raw picture.

The other way round, a game that never signals the value it named holds up
OpenRemix's queue. Switching off or shutting down waits two seconds for it, then
says so in the log.

## How it runs

`runtime/external_image.cpp`, which the texture link (`texture-link.md`) uses
too, opens the textures as Vulkan images with memory of their own
(`D3D11_TEXTURE_BIT`) and the fence as a timeline semaphore (`D3D12_FENCE_BIT`).
The rest is in `runtime/raw_light.cpp`. A frame takes both images from the external queue family,
draws `upscale/shaders/raw_light.frag` into them, and hands them back in the
general layout; the frame's one submission waits for the game's value and
signals its own.

Off, nothing is recorded and no memory is used. The two Vulkan extensions and
timeline semaphores are enabled at startup wherever the driver has them.

## Limits

- What is drawn after the composite is not in the picture: raster overlays and
  sprites, particles, halos, view models drawn as raster layers, host passes
  and the HUD. A traced view model is in it.
- Where nothing was hit and there is no sky, the colour is black: the clear
  colour is the composite's.
- A traced view model's depth reads nearer than it is (it is kept in the near
  half of the depth range, in front of the world).
- Depth is converted from OpenRemix's own, which is not reversed. Far away it is
  only as fine as that: give OpenRemix's camera a near plane that is not tiny.
- Motion vectors are not handed over.
