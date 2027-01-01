# FreeFlow: physics effects

FreeFlow is this renderer's name for its simulated effects: fire, smoke and steam (this page),
[water waves](water-waves.md) and [blood](blood.md). Its fluids are built on NVIDIA Flow, much changed;
"Flow" below is that solver.

Explosions and burning things: fire and smoke simulated by NVIDIA Flow 2.2 (JaneX, a fork of
NVIDIA's PhysX repository for path tracers, `third_party/physx`), drawn by the path tracer as an emissive,
scattering medium and lit by a sphere light at each fire. The runtime owns the
simulation; the host asks for explosions through `remix_physics_ext.h`.

## API (`public/include/remix/remix_physics_ext.h`)

| Call | |
|---|---|
| `remixapi_GetPhysicsCapabilitiesEXT` | `FLOW_VOLUMES`: explosions are simulated. `TRACED_VOLUMES`: the path tracer draws them (raster draws only their light). `FLAME_SOURCES`: steady fires are simulated too. `VAPOUR_SOURCES`, `PUSH_SOURCES`: so are steam and light smoke, and what moves them. `maxExplosions`. |
| `remixapi_CreateExplosionEXT` | Starts an explosion at the next frame: position, radius (the fireball's reach), energy 0.1–10 (1: a grenade), duration 0.02–2 s (0: 0.15), smoke 0–4, inherited velocity, seed; flags `NO_LIGHT`, `NO_SMOKE`, `UNDERWATER`, `SOURCES`. The handle out may be null: explosions end by themselves. |
| `remixapi_DestroyExplosionEXT` | Stops the source at once; its smoke lingers and fades as any other's. |
| `remixapi_EmitVolumeSourcesEXT` | This frame's volume sources: the game's own fire and smoke sprites (centre, half size, velocity, density 0–4; `FIRE`, `SMOKE`; a host group id), each emitting for one step. An explosion created with `SOURCES` adds only what the sprites lack (the dust along the ground, the light, the scene's collision). `FLAME` alone: the base of a fire that goes on burning (see Fires). `VAPOUR` alone: steam and light smoke, as dark as a `remixapi_VolumeSourceShadeEXT` in its chain says. `PUSH`, `SHOT` alone: what moves smoke, and what flies through it (see What moves smoke). |
| `remixapi_GetPhysicsStatisticsEXT` | Live, requested and dropped explosions; Flow's blocks, the volume's bytes, latency in frames, the step's CPU time. |

Units are the scene's; `rtx.native.pathtrace.sceneScale` gives metres per
unit and `rtx.native.pathtrace.volumetricUpAxis` the up axis (buoyancy,
gravity). Past `maxExplosions` the oldest explosion ends.

Hosts check the capabilities before hiding their own effects: without
`FLOW_VOLUMES` the calls succeed and show nothing.

## Explosions

Each Present, before the frame's snapshot (`runtime/physics.cpp`):

1. The registry (`scene/physics.cpp`) ages the explosions (at most 0.1 s a
   frame, none while the scene loads), drops those past duration + linger,
   and takes the frame's volume sources and their groups.
2. Each new explosion's and group's scene is gathered once: the triangles
   of the static set and the frame's opaque world draws within its reach,
   and the ground below it.
3. `physics/flow_simulation.cpp` steps Flow on its own Vulkan device on the
   renderer's GPU (matched by device UUID): a sphere emitter per explosion
   (or a ring of dust along the ground, with `SOURCES`) and per volume
   source, the gathered triangles as a collision mesh emitter,
   `stepsPerSecond` steps a second. Flow runs in centimetres.
   The step is recorded on a thread of its own, beside the frame.
4. The fork's brick export writes the 8³ bricks with something to see, four
   bytes a cell (smoke, temperature, and the sun's and the sky's transmittance
   through the smoke), into a buffer the renderer shares with Flow
   (`runtime/flow_targets.cpp`). Only a record of 64 bytes a brick is read
   back, typically two frames later (while nothing of a new blast is seen yet
   the step's thread waits for it: the next frame has it). A worker thread
   (`physics/flow_volume.cpp`) groups the bricks into at most eight boxes, each
   with a map to its bricks, and sums a glow for each. Where memory cannot be
   shared, or with `sharedMemory` 0, the bricks are read back whole.
5. The boxes go into the frame (`Frame.flowBoxes`, a device-local per-slot
   buffer of maps, uploaded when the volume changes); a sphere light per glow, or
   a flash at an explosion before its first volume, joins the frame's lights.

Raster overlays (light beams, glows, sprites) are drawn over the finished
frame. The camera fog pass leaves each pixel's share hidden by smoke and that
smoke's depth, and a blended overlay of the world fades by it where it lies
behind (`raster/shaders/raster.frag` `smokeKept`; Vulkan only).

The path tracer marches camera rays through the boxes in the camera fog pass
(`pathtrace/shaders/flow_volume.glsl`), a cell a step and over empty bricks at
once. A sample reads two cells, a random one near it and its mirror image, so that the mean is
a quadratic B-spline's: no cell edges show. It has smoke extinction and single
scattering of the sun (the scene's shadow on it from raster fog's sun map
where it runs, else one ray a box, and the clouds'), the fire's glow, the sky's and the lamps'
light where the smoke is, shadowed by the scene (the volumetrics' cells, lit
while there is smoke and emptied when it goes, and relit at once when the sun
or the sky becomes another; until they hold samples, the sky if straight up is
open), and blackbody emission from temperature. Smoke
shadows surfaces from the sun and the sky (`pathtrace/shaders/flow_shadow.glsl`), not yet from lamps.
A new explosion is thrown apart: for its first moments its round sources are
broken into smaller puffs that go their own ways, and the gas is stirred harder,
in smaller eddies. (Smooth balls took a second to get any shape.)
While there is fire or smoke the pass runs at full resolution
(`volumetricHalfResolution` applies to fog, and to a traced medium).

## Fires

A source with `REMIXAPI_VOLUME_SOURCE_FLAME_EXT`, passed again each frame, is
the base of a steady fire (a campfire, a burning prop): `radius` the burning
spot's, `density` its strength, `velocity` that of what burns. Flow has one
set of combustion numbers a simulation, and an explosion's (cooling at once,
heavy smoke) put a steady flame out within centimetres, so fires run in a
second, smaller simulation with their own (`rtx.native.physics.flow.fire.*`).
The renderer takes both volumes (while both run, each has half the boxes),
which share the emission table: a fire's temperatures
take their place on it through `glow` and `contrast`.

A fire's sphere light ignores what stands within the fire (its shadow
clearance): the middle of a burning prop's flames is inside the prop. Only
the static scene stops a fire's flames, not the thing that burns, and the
scene is gathered again when a fire has moved out of what was.

Hosts keep fog to themselves (func_smokevolume's sprites are tens of metres wide):
no grid holds it.

Hosts pass a few sources a fire (more for one on much ground), at its base or on the burning model's
surface; the simulation makes the flames above them. Without
`FLAME_SOURCES`, keep drawing the game's own.

If Flow cannot start (no Vulkan device match, a creation failure) the feature
switches itself off and says why in the log; rendering goes on.

## Settings

### `rtx.native.physics.flow.`

| Setting | Default | |
|---|---|---|
| `enabled` | 1 | FreeFlow as a whole. 0: no fire, smoke or steam, of the host or of mods, no water waves and no blood, whatever their own settings say. |
| `quality` | `medium` | `low`, `medium`, `high` set the three simulations' `cellSize` and `maxBlocks`, `stepsPerSecond` and `marchSteps`, whatever those say; `custom` takes them as they are. |
| `maxExplosions` | 8 | Live explosions at most (1–64). |
| `linger` | 8 | Seconds an explosion stays after its source stops. |
| `cellSize` | 0.04 | Metres a simulation cell. |
| `maxBlocks` | 1536 | (With `quality` `custom`, as `cellSize`, `stepsPerSecond`, `marchSteps`.) Flow's sparse blocks (32×16×16 cells each, 0.41 MB of video memory) at most. A grid starts with a third of them, grows to all at once when the smoke needs it, and gives the memory back once it is gone. One explosion fills 100–500, by its size. As they fill up, smoke fades sooner; past three quarters the faintest blocks go first, so a new explosion always has room. |
| `warmStart` | 1 | Start the simulations in the background once a host asks for the capabilities, so the first explosion, fire or steam does not wait for them, or freeze the picture while they are made. |
| `stepsPerSecond` | 60 | Simulation steps a second: the volume changes at most this often. |
| `sharedMemory` | 1 | Flow writes its bricks into the renderer's memory; 0: they go through system memory. |
| `computeQueue` | 0 | Run Flow on a compute queue (no faster where it was tried). |
| `calmStepsPerSecond`, `calmDistance` | 30, 30 | The same while everything simulated is old smoke, out of view or farther away than this many metres, whenever frames take more than 22 ms, and while all simulations together hold more than 900 blocks. Fires and explosions each decide for themselves. |
| `smokeFade`, `coolingRate`, `buoyancy`, `vorticity` | 0.25, 20, 2, 5 | Flow's advection: smoke fade per second, cooling, lift per temperature, vorticity confinement. |
| `turbulence` | 10 | Curl noise stirring the fire and the smoke, m/s²: a smooth ball at 0, billows higher up. |
| `fuelDarkening` | 0.5 | How much less gas that has yet to burn glows (e^-x per unit of fuel): flames as sheets, not lumps. |
| `expansion` | 6 | The blast's outward push. |
| `smokePerBurn` | 3 | Smoke made per unit of fuel burnt. |
| `sourceScale` | 0.4 | The emitting sphere's radius over the explosion's. |
| `dustWeight`, `burnRate`, `heatPerBurn` | 0.5, 1.2, 2.18 | The dust's weight (it settles and spreads), how fast the fuel burns, the heat it gives. |
| `dustSpread`, `columnRise` | 1, 1 | The ground ring's outward and the column's upward speed. |
| `collision` | 1 | Keep the smoke out of the scene's geometry near each explosion. |
| `maxSources` | 1024 | Volume sources a frame (1–1024). |
| `spriteScale`, `spriteHeat`, `spriteSmoke` | 0.39, 4, 4 | A source's sphere per sprite half size, its heat and smoke at density 1. |
| `smokeDensity` | 3.5 | Extinction per metre at smoke density 1. |
| `smokeColor.r`, `.g`, `.b` | 0.15 each | The smoke's albedo: dust and soot. Near 0 (it was 0.06) no sun lights it, and its own shading, and with it its shape, is lost. |
| `marchSteps` | 128 | Samples at most along a camera ray through a box; one a cell up to that. |
| `temperatureMax`, `ignition` | 2, 0.1 | Flow's temperatures mapped to the emission table. |
| `kelvinMin`, `kelvinMax` | 1000, 2600 | The fire's colour from ignition to `temperatureMax`. |
| `emissionScale` | 40 | Radiance per metre at `temperatureMax`. |
| `lightScale` | 1 | The sphere lights' power over the volume's emitted power. |

### `rtx.native.physics.flow.fire.`

| Setting | Default | |
|---|---|---|
| `enabled` | 1 | Simulate steady fires (the `FLAME_SOURCES` capability). |
| `cellSize`, `maxBlocks` | 0.02, 1024 | Metres a cell, Flow's sparse blocks at most. A fire on much ground burns in cells up to four times as wide, so that the grid holds it. |
| `coolingRate`, `buoyancy`, `vorticity`, `turbulence`, `fuelDarkening` | 3, 13, 5, 9, 0.8 | As the explosions'. |
| `burnRate`, `heatPerBurn`, `smokePerBurn`, `smokeFade` | 1, 2, 0.4, 0.6 | As the explosions'. |
| `heat`, `fuel` | 1, 2 | A source's at density 1; more fuel: taller flames. |
| `sourceScale`, `flicker` | 0.7, 0.7 | A source's sphere over its radius, and how unevenly it burns. |
| `soot` | 18 | How much of what burns behind them a large fire's flames hide, per metre at their hottest. A small fire's hide nothing. |
| `glow`, `contrast` | 1.15, 2.2 | The temperatures on the emission table, and how much the hottest gas stands out. |

### `rtx.native.physics.flow.vapour.` and more

| Setting | Default | |
|---|---|---|
| `vapour.enabled` | 1 | Simulate steam and light smoke (the `VAPOUR_SOURCES` capability). |
| `vapour.cellSize`, `vapour.maxBlocks` | 0.0625, 1024 | Metres a cell (wider for a tall column, as a large fire's), Flow's sparse blocks at most. |
| `vapour.smoke`, `vapour.density`, `vapour.color` | 1.8, 3, white | A source's smoke at density 1, its extinction per metre, its albedo. |
| `vapour.fade`, `vapour.coolingRate`, `vapour.buoyancy`, `vapour.vorticity`, `vapour.turbulence` | 0.75, 0.8, 2.2, 4, 7 | As the explosions'; `fade` is a share a second. |
| `push` | 1 | How firmly things push smoke and fire; 0: nothing does. |
| `waterSteam` | 1 | Water throws plumes and puts out fire (see Water and fire). |

The developer panel's Sky & effects tab has a **FreeFlow** section with `enabled` and `quality` (and what it stands
for, when `custom`). The rest is for the host: which effects of its game it hands over, and their look, the water's
and the blood's too, belong in its own panel (SourcePT's tab). A host that turns its effects off should stop
handing them over and leave `enabled` alone, so that mods keep theirs.

## Steam and light smoke

`VAPOUR` sources feed a third simulation, made when the first one comes (what
comes in the third of a second before it is ready is not shown). Nothing in it
burns, so Flow's fuel channel carries how dark the smoke is: the brick export
tells fuel over smoke in place of the temperature, and the march shades from
the vapour's colour towards black by it. White steam and a chimney's grey share
one grid. White vapour is lit as light that scatters in it many times leaves it (an
approximation); dark smoke is not. It steps at `calmStepsPerSecond` unless something stirs it.

USD mods place fires, smoke and steam of their own ([USD mods](usd-mods.md#fire-smoke-and-steam)).

## What moves smoke

While there is smoke or fire, `runtime/physics.cpp` (gatherPushes) hands each
simulation up to 64 balls that take the gas in them along and add none:

- what moves in the scene: opaque dynamic draws, as a few balls along their
  longest side, or one for each larger bone (`physics/flow_movers.cpp`), at the
  speed their transforms change. The host does nothing for this;
- whoever holds the camera;
- a new explosion, outwards, where smoke of another was there before;
- the host's `PUSH` sources.

A `SHOT` clears a channel along its way, which stays open for a fifth of a second.

## Water and fire

With the traced water (`docs/features/water-waves.md`), an explosion under the
surface, or a splash wider than 0.7 m, throws a column of vapour off it; fire
below the surface is out, and steams for a moment (steamOffWater).

## Testing

- `tests/scene/physics.cpp`: validation, lifetimes, budgets, sources, flames
  and groups, vapour, pushes and shots, the emission table.
- `tests/physics/flow_volume.cpp`: boxes and their maps, glows, cut readbacks, the
  scene's triangles, calm steps, moving bodies.
- `samples/remix-cornell`: `FIRE=1` keeps a fire burning on the floor. `EXPLODE=N` starts an explosion on the floor at
  frame N and prints the statistics; `REMIX_FLOW_PROFILE=1` prints the
  step's CPU phases and each gathered site. It also writes
  `flow-<n>.txt` (Flow's GPU passes, blocks, memory, CPU time; every 60 steps) and
  `flow-<n>.emitters` (what `flow/bench` replays, up to 100 MB) into `REMIX_CONFIG_DIR`. `PASSES=N` prints the GPU passes'
  mean times over the last N frames.

## Build

- **Flow**: `-Dflow=auto` (default) builds it when `third_party/physx/PhysX`
  is checked out (`git submodule update --init third_party/physx/PhysX`; no
  recursive update is needed). Its HLSL is compiled at build time on the host (Linux or Windows)
  by `scripts/shaders/flow.py` with the pinned slang; the generated headers
  serve the Windows cross build too.

Flow is linked statically and exports nothing. Not on Metal.
