# RemixFX effects

Screen effects written for Remix Plus (RemixFX) run here from the same files,
unchanged: a `<name>.remixfx.slang` source, whose `//! remixfx` header lines name
its passes, textures and settings, with its compiled shaders beside it. The
format is Remix Plus's; its `documentation/RemixFx-Shader-Guide.md` describes it.
Vulkan only.

| Key (`rtx.postfx.external.`) | Default | |
|---|---|---|
| `enabled` | 1 | Run effects at all. |
| `effectSearchPath` | `remix-shaders` | The folder, searched with its subfolders; a relative one starts at the game's program. |
| `effectEnabledStates` | | `bloom=1;rain=0` switches effects by id. One not named follows its header. |
| `effectParameterValues` | | `bloom/strength=0.5;rain/tint=1 0.9 0.8` sets effects' settings. |

The names are those of Remix Plus. A host sets them with
`remixapi_SetConfigVariable`; for the last two it names only the entries it
changes. A setting whose header has `param.<id>.gameValue = <key>` follows
`remixapi_SetGameValue(<key>, ...)` while that value can be read. The log names
each setting that follows one, and once each game value that no effect of the
folder follows.

The developer panel lists the effects on the Post-Process tab, under "Effect
files", each with its switch, its time on the graphics card and, if it cannot
run, the reason.

## Installing an effect

Copy the source, its `<name>.remixfx.<entry point>.spv` files and any images it
names. Nothing is compiled from source here: an effect without its compiled
shaders is skipped. Remix Plus leaves them beside the source when it compiles
one. Effects run in the order of their paths. Images are read as DDS or PNG (and
the other formats of `scene::loadTexture`), their largest level only.

An effect that cannot run (a shader that does not match its header, a missing
image, a shader feature the device lacks) is skipped with one line in the log.
The folder is read once, on a thread of its own, when effects are switched on
or the folder changes; new files need a restart.

## Where effects run

- `effect.domain = hdr`: in `PathTracer::prepare`, on the linear frame after
  the upscaler and motion blur, before exposure metering, bloom and tone
  mapping. Path tracing only. A frame that is shown again without being traced
  is not run twice, and diagnostic views are left alone.
- `effect.domain = display`: on the finished picture with the view model,
  before the host's screen passes (`remixapi_SubmitHostPassesEXT`), the frame
  that frame generation takes, and the HUD. Every backend. The picture is
  gamma 2.2 encoded; the effects read and write it linear, 1 being white
  (HDR10: paper white, with values above it).

`postfx::RemixFx` (`postfx/remixfx.cpp`) copies the picture into an RGBA16F
image, runs the effects between that and a second one, and writes the result
back. Alpha stays the frame's own: effects read 1. An effect that is off records
nothing, and its scratch textures are released; those marked `persist` and
those from files stay. With every effect of a place off, nothing is copied there
either.

`effect.skipAtZero = <parameter>` (OpenRemix's own header line; Remix Plus warns
of it and ignores it) is for an effect that hands its input on unchanged while
that setting is zero: the number of raindrops, a flag the game sets. In a frame
where no component of it is above zero, after the game's value was read, the
effect records nothing, as if it were off, and where that goes for every effect
of a place the picture is not copied there either. The effect's author promises
that the pass would only have copied the picture; nothing checks it.

## What shaders read

Descriptor set 0 and the numbers of `remixfx_bindings.slangh`.

| Input | |
|---|---|
| Colour, output, own textures, settings, samplers | As in Remix Plus. |
| Linear depth | The denoiser's guide: positive distance along the view, 1e10 where no surface is (`linearDepthMissValue`). |
| Motion | The denoiser's guide, to the previous frame, in render pixels. |
| Exposure | The manual exposure times the automatic one. The latter is read back, so one or two frames old. |
| Camera matrices | All twenty. View z grows forward and projected y points up, whatever the game's camera does, so `cameraFlags` is always 0 (left-handed). |
| Sizes, near plane, metres, time, frame index, `historyInvalid`, `cameraCut` | As in Remix Plus. |
| `preExposure`, `preExposureHistoryRatio` | Always 1: the frame is not pre-exposed. |

Not supplied, with their `availableInputs` flag off and an empty image bound:
world normal, albedo, roughness, surface flags, object picking, cone radius,
blue noise, projected depth, the depth of field's focus state (and its focus
values, which are 0) and distortion volumes. Without the path tracer there is no
depth, motion, exposure or camera either. An effect that asks `remixFxHasInput`
first handles all of these; one that does not reads zeros.

## Limits

- Shaders may use the capabilities slangc emits for plain float and integer
  code, unformatted storage images and, where the device has them, wave
  operations. 16-bit and 64-bit types are refused.
- No live reload, no settings panel for the effects' own settings, no
  `rtx.postfx.stackOrder`: effects cannot be placed between built-in passes.
- The OpenXR eyes are resolved before the display effects and do not show them.
  With frame generation, particles are drawn after them.
- Display effects on an 8-bit picture are stored without dithering.

## Tests

`remix-remixfx-manifest-test` is Remix Plus's own test of the header reader.
`remix-remixfx-test` covers the shader check, the option text and the camera
values; `remix-remixfx-test <folder>` checks every effect in a folder and names
what is missing. Neither needs a graphics card.
