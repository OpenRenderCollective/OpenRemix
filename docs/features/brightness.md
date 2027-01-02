# Brightness by day and by night

Automatic exposure (`src/native/postfx`, `meter.h` and `shaders/postfx.comp`) measures the light on the scene, not the
colours of its surfaces, and shows its average at `autoExposureTarget`. At the defaults a night is then shown as bright
as a day. All options are under `rtx.native.pathtrace.`.

| Option | Default | What it does |
|---|---|---|
| `autoExposureTarget` | 0.2 | Brightness a daylight scene is shown at |
| `autoExposureNightStops` | 0 | Stops a night is shown darker (negative) than that |
| `autoExposureMinEv`, `autoExposureMaxEv` | -16.3, 3.1 | Limits of the exposure, in stops |
| `autoExposureSky` | 1 | Weight of a sky pixel against one of the scene, 0 to 1 |
| `emissiveDisplayLevel` | 0 (no limit) | The most a glowing opaque surface shows, in display white |

- **Night.** With the NUMOS sky the renderer knows the luminance of its radiance (`sky::Renderer::luxPerUnit`). Below
  EV100 4 (a lit street) all of `autoExposureNightStops` applies, above EV100 12 (an overcast day) none, in between a
  share in proportion. A brighter scene never shows darker. Without NUMOS, or in Forward+ and on Metal, the option does
  nothing. A night needs a high `autoExposureMaxEv` (16): at the default the limit, not the rule, decides.
- **Sky**, with `autoExposureNightStops` or `autoExposureSky` changed. A sky darker than 800 cd/m2 loses weight, down to
  2 % at 80 cd/m2: a black sky does not brighten the street below it.
- **Little scene in view**, with either changed. Under 5 % of the full weight the exposure stays as it is.
- **Glowing surfaces.** The limit follows the exposure, so signs look alike by day and by night. Up to half of it nothing
  changes, above that the glow rolls off in its own colour and keeps its drawing. The light it gives is not limited, and
  neither are additive layers (flames, sparks). Metal has no limit.
