# Sky

`rtx.native.sky.enabled` (0/1, default 0; the **Sky** tab, **NUMOS sky**) draws a
physically based sky: atmosphere, volumetric clouds, weather, aerial
perspective (haze, height fog, sun shafts), the sun, the moon, stars and
lightning. It is [NUMOS](https://github.com/Kim2091/numos-sky) by Kim2091
(Sparkles), Apache-2.0, built from the `third_party/numos/numos-sky` submodule
(`-Dsky=disabled` leaves it out). The path tracer uses it fully (below); the
raster backend draws the sky, clouds and haze over its frame (Raster). The
Metal backend does not draw it yet.

## What it does to the frame

- **Sky.** Camera rays that miss the scene see NUMOS's sky and clouds; every
  other ray that misses (bounces, sky lighting, volumetrics, SHARC) samples
  NUMOS's sky baked into a 512×256 environment each frame.
- **The light.** The scene's distant light is the brightest of NUMOS's sun,
  moon and lightning flash. A flash kilometres away lights the scene as a disc
  of its size would.
- **Cloud shadows.** The sun's light on surfaces and in the volumetric medium
  passes through the clouds: NUMOS's cloud shadow map, resampled into a 4 km
  box around the camera in 8 m texels.
- **Haze.** Aerial perspective and NUMOS's height fog cover the scene before
  upscaling; the near haze, computed on a coarse grid, is upsampled against
  the scene's depth so it does not bleed across silhouettes
  (`rtx.atmosphere.aerialPerspectiveUpsampleDepthTolerance`). The opaque world (`trace::skyOccluderInstanceMask`, instance mask
  bit 3) shadows them, and NUMOS measures the ground level from it.
- **Game sky.** `rtx.native.sky.gameSky`: `hide` (default) draws NUMOS in place
  of the game's sky, `under` keeps the game's sky behind the clouds and haze,
  `over` leaves sky pixels alone.

## The v3 haze

`rtx.atmosphere.hazeMode 1` replaces the haze with NUMOS's newer one: the fog
scatters sun and sky light with their shadows, the sun's shadows go on past the
fine grid, and fog volumes and rooms have air of their own. The sky draws the
older haze while v3's shaders compile, and keeps it on a device whose limits do
not hold v3's bindings. What each path sees:

- **What the camera sees**, sky included: the haze between the camera and the
  surface, the cloud or the open sky, laid over the finished picture before
  upscaling. Under water (`remixapi_CameraMediumEXT`) none is laid.
- **Bounces and reflections that reach the sky**: the fog of the whole way is
  in the 512×256 environment. It is taken from the camera's place, not from
  each surface, and without the scene's shadows.
- **Sun and moon on surfaces**: dimmed by the fog on their way to each point.
  Effects drawn over the frame take the dimming at the camera's place.
- **A mirror or a portal that shows a surface**: the haze of the whole distance
  the light travelled, taken along the camera's ray. A blurred reflection or a
  bounce that hits a surface has no fog on the way between the two.
- **A screen whose camera sees the sky**: the fog of that direction from the
  main camera's place, then the air up to the screen.
- **Volumetrics** (`rtx.native.pathtrace.volumetrics`): the haze takes their
  place. Their fog, the game's or the override's, becomes the least density of
  the haze's fog, in its colour; the grids are not marched and raster fog is
  not drawn. With volumetrics off the game's fog is left out, as before.
- **`gameSky under`**: where the game's own sky lets NUMOS's through, the fog
  is laid twice (once in the environment, once over the picture).

Without ray queries, and on the raster backend, sun and sky light in the haze
is not shadowed by the scene. The Metal backend keeps the older haze.

What a game can tell it (API below): that the camera is in a room, whether that
room is sealed, its fog volumes, and through `remixapi_SetFogState` its fog
(with volumetrics on). In a room the fog is `hazeInteriorFogVisibilityMeters`
or the game's, whichever is denser, and the open air's height fog is left out
everywhere: in the view through a window too. Nothing is guessed: a game that
says nothing is in the open air, where roofs and walls still shadow the haze.
The ground NUMOS measures for the fog is that of opaque surfaces, so by a lake
it is the bed: no instance mask bit holds water alone.

### Its defaults

With `hazeMode 1` the settings below start with fast values in place of
NUMOS's own (`src/native/runtime/sky_defaults.h`). They were tested together and
belong together: the coarser grid shows rings of squares around the sun unless
`hazeSunPhasePerPixel` is on. A value set by the profile or the host wins, and
**Reset** in the Sky tab gives the default again. `hazeMode 0` takes none of
them, not even while it stands in for v3, and neither does the reference,
`hazeMode 2`.

| Setting (`rtx.atmosphere.*`) | With v3 | NUMOS's own | |
|---|---|---|---|
| `aerialPerspectiveFroxelSizePixels` | 6 | 8 | The near haze's grid: cells this many pixels wide, |
| `aerialPerspectiveFroxelMaxColumns` | 320 | 0 | but no more than so many across the screen, |
| `aerialPerspectiveFroxelDepthSlices` | 160 | 96 | in so many steps of depth, |
| `aerialPerspectiveFroxelLinearDepthMeters` | 8 | 0 (2 m) | evenly thin up to here. |
| `hazeSunPhasePerPixel` | 1 | 0 | The glow around the sun per pixel. |
| `hazeSunShadowMap` | 2 | 0 | The sun's shadows from a map, where the grid has 2 million cells or more. |
| `hazeSkyVisibilityCellPixels`, `hazeSkyVisibilitySlices` | 12, 96 | 0, 0 | Sky light in the air on a coarser grid. |
| `hazeFarSunInterval` | 2 | 1 | Far shadows checked every fourth frame per column. |
| `hazeFogLightTable`, `hazeRollNoiseTexture`, `hazeRollSkipThinFog` | 1 | 0 | The fog's light and wisps from tables. |

What they give up against v3 with every spot traced: the sun's shadows in the
haze follow moving things a few frames late, thin things far away may cast
none, and sky light in the air is coarser. The next table has the details.

What makes v3 faster. The first six read tables, maps or coarser grids; the
rest save or spread work. The differences are NUMOS's own figures. The ones
without a value in the table above are off until they are set.

| Setting | Try | What changes in the picture |
|---|---|---|
| `hazeFogLightTable` | 1 | The fog's sky light comes from a table by height, within about half a percent. |
| `hazeSkyFogLut` | 1 | The fog in front of the open sky comes from a table by direction, within about half a percent; the glow around the sun stays exact. |
| `hazeCloudFogShortcut` | 1 | Fog in front of high clouds is the sky's beside them: less than a rounding step. |
| `hazeRollNoiseTexture` | 1 | Rolling fog only: like wisps, not the same ones; they repeat. 16 MB. |
| `hazeSunShadowMap` | 1 (always), 2 (fine grids) | The sun's shadows in the haze come from a map: moving things a few frames late, thin poles and branches may lose theirs far away. |
| `hazeSkyVisibilityCellPixels` | 12 | Sky light in the air is measured on a coarser grid; above 16 it reaches a little past doorways. `hazeSkyVisibilityCellFilter` 1 smooths it. |
| `hazeFarSunInterval` | 2 to 4 | Shadows of distant ridges in the far haze follow a few frames late. |
| `hazeFarSunHalfRays` | 1 | The same shadows have coarser steps along the view. |
| `hazeLitMediumInterval` | 2 | Every other slice keeps last frame's light: wisps and shaft edges a little softer in motion. |
| `aerialPerspectiveFarLutInterval` | 2 to 4 | Changes of the sun and clouds reach the distant air that many frames late. |
| `hazeRollSkipThinFog` | 1 | Rolling fog only: no wisps where they would change the haze by less than a rounding step. |
| `hazeSkipEmptyInterior` | 1 | None: a room without fog is left out. |

In the **Sky** tab, **Haze and fog** has the choice of the haze, the fog, rooms
and rolling fog, and three boxes for these. Two are on from the start: **Faster,
looks the same** (the fog light table, the stored wisps and the skipped ones)
and **Faster, shadows a little less exact** (the shadow map, the coarser sky
light and the far shadows). **More shortcuts** has the others, which were not
tested with them, and is off. Under **Quality**, High and Ultra keep v3's grid;
Low and Medium have coarser ones, not tested with it. Two of the look settings are not physical: **Clear air around
the camera** (`hazeNearFadeMeters`) and **Even light in a room's fog**
(`hazeInteriorAmbient`); both are 0 unless set.

The first four need shaders of the sky's own that read the tables, compiled
when one of them is on, as two are by default.

## Raster

With the raster backend, NUMOS's sky and clouds replace the game's sky (or
sit over or under it, `gameSky`) and its haze covers the world, before the view
model and the HUD. The frame is display-referred, so the sky's light is
exposed by `rtx.native.sky.rasterExposure` (default 1) and tone mapped.
The game draws its own fog there; `hazeMode 1` adds NUMOS's fog and does not
dim the game's sunlight.
There is no scene light: the game lights its own world. Without the path
tracer's TLAS the haze is unshadowed and NUMOS uses the configured ground
level.

## Settings

The **Sky** tab shows the common settings with ranges for each, a weather
preset menu, and every NUMOS setting under **All NUMOS settings** (the tooltip
of each is NUMOS's description). All of them are `rtx.atmosphere.*` keys,
NUMOS's own names, saved in the profile and settable with
`SetConfigVariable`.

| Setting | Default | |
|---|---|---|
| `rtx.native.sky.enabled` | 0 | The NUMOS sky. |
| `rtx.native.sky.gameSky` | hide | `hide`, `under`, `over` (above). |
| `rtx.native.sky.radianceScale` | 1 | Scales the sky's light in the scene. |
| `rtx.native.sky.ignoreGameControl` | 0 | Keep the profile's time and weather when the game sets them (API below). |
| `rtx.native.pathtrace.volumetricUpAxis` | 3 | The world's up axis: 1 Y, 2 Z, 3 Auto (from the camera). A wrong axis turns the sky on its side. |
| `rtx.atmosphere.hazeWorldScale` | 1 | The haze's world relative to the game's. Below 1 hazes small worlds (0.2 makes a block of 1 m count as 5 m of air). |
| `rtx.atmosphere.hazeMode` | 0 | Which haze fills the air: 0 the older one, 1 the v3 haze (below, with defaults of its own), 2 a slow, noise-averaging reference of v3 for comparing. |
| `rtx.atmosphere.timeOfDayHours` | 12 | The time of day; `timeCycleEnable` runs it, a day in `dayLengthMinutes`. |
| `rtx.atmosphere.nightGainStops` | 0 | Brightens the night (moonlight, starlight, airglow) for a display. |
| `rtx.atmosphere.starGainStops`, `moonlightGainStops`, `moonDiscGainStops` | 0 | The night's balance on top of the night gain: the stars and Milky Way, the moons' light, and the drawn moon discs alone. |
| `rtx.atmosphere.cloudCirrusEnable`, `cloudAltocumulusEnable` | 0 | The thin high cloud sheets: cirrus streaks and broken altocumulus. |
| `rtx.atmosphere.cloudRandomStart` | 1 | The clouds start at a random place each session. 0: the same clouds every time, for comparing pictures. |
| `rtx.atmosphere.qualityLevel` | 0 | NUMOS's GPU cost level on top of the quality settings: 0 high, 1 medium, 2 low. A setting of the machine: seeds neither carry nor change it. |
| `rtx.atmosphere.aerialPerspectiveDebugView` | 0 | Shows one measurement of the haze per pixel (sun or sky visibility, brightness, transmittance) with a scale strip; 0 is off. |

The scale of the world comes from `rtx.native.pathtrace.sceneScale` (meters per
game unit). The stars and Milky Way are NUMOS's procedural galaxy, generated
at build time (`scripts/shaders/sky.py`, which needs numpy; without it the sky
has no stars). The moon's surface is NASA's (ThirdPartyLicenses.txt).

## API

`public/include/remix/remix_sky_ext.h`: the game's live time, weather and
lightning, never saved, applied over the profile unless it sets
`ignoreGameControl`. Look the functions up by name.

| Function | |
|---|---|
| `remixapi_SetSkyTimeEXT` | Time of day, day of year and the clock's day length; null hands time back. |
| `remixapi_SetSkyLightsEXT` | The game's own sun and moon directions, in place of the time of day's sun and Earth's Moon; null hands them back. |
| `remixapi_SetSkyWeatherPresetEXT` | Eases to a NUMOS weather preset (Clear, Fair, PartlyCloudy, Cloudy, Overcast, Haze, Fog, Storm, Drizzle, Altostratus) and sets the precipitation intensity. |
| `remixapi_SetSkyWeatherFieldEXT` | One NUMOS weather field (cloud coverage, type, density, base, wind, fog, lightning rate…) over the preset. |
| `remixapi_ClearSkyWeatherEXT` | Eases back to the profile's weather. |
| `remixapi_TriggerSkyLightningEXT` | A strike, at a position or placed automatically. |
| `remixapi_SetSkyLensEXT` | A magnifier lens (a telescopic sight) in one of 4 slots: eyepiece, objective, axis and magnification, set each frame it moves; null removes it. The sky seen through it (clouds, sun, moons, stars) is magnified; the game supplies the magnified scene. |
| `remixapi_SetSkyPlaceEXT` | The camera is in a room (it gets air of its own), in one that lets no daylight in, or in another world than before; null is the open air. |
| `remixapi_SetSkyFogVolumesEXT` | The scene's own fog places: boxes and ellipsoids that add fog, take it away or replace it, up to 256 (v3 draws the 64 nearest in view). |
| `remixapi_GetSkyStateEXT` | Last frame: active, the distant light's kind and direction, time of day, weather transition, cloud coverage, precipitation. |

## How it runs

`src/native/sky/`: `bridge.cpp` implements NUMOS's GPU interface over the
renderer's Vulkan device; `renderer.cpp` records NUMOS's frame after the TLAS
builds, bakes the environment and the cloud shadow box (`shaders/*.slang`,
OpenRemix's adapters), dispatches the screen clouds after the scene's depth
and composites before the upscaler. The shaders are Slang, compiled at build
time with a pinned slangc (`scripts/shaders/toolchain.py --slang`) and checked
against NUMOS's pass table. Only the passes the settings can run are compiled
(`passes.h`); a feature turned on later joins once its passes are compiled, and
the sky draws without it until then. Their SPIR-V translates to MSL with the pinned
SPIRV-Cross. The Sky tab's GPU time needs **GPU pass timers** (Diagnostics).
