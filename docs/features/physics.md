# Physics effects

Two effects from NVIDIA's PhysX 5.9.1 repository (`third_party/physx`), each
owned by the runtime and asked for by the host through `remix_physics_ext.h`:

- **Explosions**: fire and smoke simulated by NVIDIA Flow 2.2, drawn by the
  path tracer as an emissive, scattering medium and lit by a sphere light at
  each fire.
- **Splashes**: water thrown up where something meets a water surface,
  simulated by PhysX as a position-based fluid on the GPU (CUDA), with its
  spray, colliding with the scene, and drawn as water: a smooth surface around
  the particles (PhysX's isosurface), a mesh the runtime owns, traced like any
  other (reflected, refracted, shadowed).

## API (`public/include/remix/remix_physics_ext.h`)

| Call | |
|---|---|
| `remixapi_GetPhysicsCapabilitiesEXT` | `FLOW_VOLUMES`: explosions are simulated. `TRACED_VOLUMES`: the path tracer draws them (raster draws only their light). `GPU_PARTICLES`: splashes are simulated and drawn. `maxExplosions`. |
| `remixapi_CreateExplosionEXT` | Starts an explosion at the next frame: position, radius (the fireball's reach), energy 0.1–10 (1: a grenade), duration 0.02–2 s (0: 0.15), smoke 0–4, inherited velocity, seed; flags `NO_LIGHT`, `NO_SMOKE`, `UNDERWATER`, `SOURCES`. The handle out may be null: explosions end by themselves. |
| `remixapi_DestroyExplosionEXT` | Stops the source at once; its smoke lingers and fades as any other's. |
| `remixapi_EmitVolumeSourcesEXT` | This frame's volume sources: the game's own fire and smoke sprites (centre, half size, velocity, density 0–4; `FIRE`, `SMOKE`; a host group id), each emitting for one step. An explosion created with `SOURCES` adds only what the sprites lack (the dust along the ground, the light, the scene's collision). |
| `remixapi_SpawnSplashEXT` | A splash at the next frame: kind `IMPACT` (a crown and a jet), `PLUME` (a blast at the surface: a column and a skirt) or `WAKE` (spray ahead of a moving body); position on the water's surface, the impactor's velocity and size, energy 0.1–10 (1: a body falling in from a few metres), seed. It ends when its water has fallen back through the surface. |
| `remixapi_GetPhysicsStatisticsEXT` | Live, requested and dropped explosions; Flow's blocks, the volume's bytes, latency in frames, the step's CPU time; live and requested splashes, water and spray particles, the splash step's time. |

Units are the scene's; `rtx.native.pathtrace.sceneScale` gives metres per
unit and `rtx.native.pathtrace.volumetricUpAxis` the up axis (buoyancy,
gravity). Past `maxExplosions` the oldest explosion ends; past
`splash.maxParticles` the oldest splash goes.

Hosts check the capabilities before hiding their own effects: without
`FLOW_VOLUMES` or `GPU_PARTICLES` the calls succeed and show nothing.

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
4. Flow's NanoVDB export is read back (smoke and temperature, typically two
   frames old) and a worker thread (`physics/flow_volume.cpp`) turns its 8³
   leaves into at most eight non-overlapping boxes of two-word cells
   (coarsened by 2 past `maxCells`): smoke and temperature, and the light
   folded in on the CPU (the sun's and the sky's transmittance through the
   smoke, the fire's light), and a glow for each box.
5. The boxes go into the frame (`Frame.flowBoxes`, a device-local per-slot
   cell buffer uploaded when the volume changes); a sphere light per glow, or
   a flash at an explosion before its first volume, joins the frame's lights.

The path tracer marches camera rays through the boxes in the camera fog pass
(`pathtrace/shaders/flow_volume.glsl`): smoke extinction and single
scattering of the folded light (the scene's shadow on the sun from raster
fog's sun map where it runs, else one ray a box), and blackbody emission from
temperature. Smoke does not yet shadow surfaces.

If Flow cannot start (no Vulkan device match, a creation failure) the feature
switches itself off and says why in the log; rendering goes on.

## Splashes

PhysX's CPU libraries are linked into the runtime; its CUDA library,
`PhysXGpu_64.dll` / `libPhysXGpu_64.so`, is loaded at run time from beside
the runtime (`REMIX_PHYSX_GPU` names another path). At the first Present with
splashes enabled, a thread of its own loads it and creates the CUDA context on
the renderer's GPU (the CUDA device with the Vulkan device's UUID), a GPU
scene and one PBD particle system of water. Until that is up, and if it
fails (no CUDA driver, the library missing, an older GPU), `GPU_PARTICLES` is
off and splashes are dropped; the log says why.

Each Present (`runtime/physics.cpp`, `physics/physx_world.cpp`):

1. Each new splash's scene is gathered as an explosion's is, around it, less
   the triangles lying flat at its height (the water's own surface).
2. The frame's splashes, time and collision go to a worker thread that owns
   the PhysX scene; it never runs under the API's lock. Each splash becomes a
   particle buffer of its own (water and its diffuse spray), launched on a
   lattice of `spacing` (`launchSplash`), and the scene's triangles a static
   GPU triangle mesh. It steps at 60 Hz (at most four steps a frame) and
   reads the particles back.
3. On a job's last step, the particle system's post-solve callback makes the
   water's surface on the GPU: the positions smoothed, each particle
   stretched along its neighbours (anisotropy), and a sparse grid isosurface
   around the fluid particles (`PxSparseGridIsosurfaceExtractor`, cells of
   0.75 `spacing`), read back as triangles wound out of the water.
4. Water that has fallen back below its splash's surface is gone: it leaves
   the fluid phase (out of the surface and the water's density); a splash
   whose water has all gone, or past `lifetime`, is retired.
5. What was read back last is drawn: the surface as a triangle mesh (a soup
   of a power-of-two capacity, rewritten each step: translucent, index
   1.333), and an icosahedron per spray particle (translucent too; small
   opaque flecks shade black). With `surface` off, or if the extractor cannot
   be made, an icosahedron of water per water particle instead.

## Settings

### `rtx.native.physics.flow.`

| Setting | Default | |
|---|---|---|
| `enabled` | 1 | Simulate explosions. |
| `maxExplosions` | 8 | Live explosions at most (1–64). |
| `linger` | 8 | Seconds an explosion stays after its source stops. |
| `cellSize` | 0.095 | Metres a simulation cell. |
| `maxBlocks` | 4096 | Flow's sparse blocks (32×16×16 cells each). |
| `stepsPerSecond` | 60 | Simulation steps a second: the volume changes at most this often. |
| `smokeFade`, `coolingRate`, `buoyancy`, `vorticity` | 0.25, 20, 2, 0.6 | Flow's advection: smoke fade per second, cooling, lift per temperature, vorticity confinement. |
| `expansion` | 6 | The blast's outward push. |
| `smokePerBurn` | 3 | Smoke made per unit of fuel burnt. |
| `sourceScale` | 0.4 | The emitting sphere's radius over the explosion's. |
| `dustWeight`, `burnRate`, `heatPerBurn` | 0.5, 1.2, 2.18 | The dust's weight (it settles and spreads), how fast the fuel burns, the heat it gives. |
| `dustSpread`, `columnRise` | 1, 1 | The ground ring's outward and the column's upward speed. |
| `collision` | 1 | Keep the smoke out of the scene's geometry near each explosion. |
| `maxSources` | 256 | Volume sources a frame (1–1024). |
| `spriteScale`, `spriteHeat`, `spriteSmoke` | 0.39, 4, 4 | A source's sphere per sprite half size, its heat and smoke at density 1. |
| `maxCells` | 2097152 | A box's cells before it is coarsened. |
| `smokeDensity` | 0.92 | Extinction per metre at smoke density 1. |
| `smokeColor.r`, `.g`, `.b` | 0.022 | The smoke's albedo. |
| `marchSteps` | 48 | Samples along a camera ray through a box. |
| `temperatureMax`, `ignition` | 2, 0.1 | Flow's temperatures mapped to the emission table. |
| `kelvinMin`, `kelvinMax` | 1000, 2600 | The fire's colour from ignition to `temperatureMax`. |
| `emissionScale` | 40 | Radiance per metre at `temperatureMax`. |
| `lightScale` | 1 | The sphere lights' power over the volume's emitted power. |

### `rtx.native.physics.splash.`

| Setting | Default | |
|---|---|---|
| `enabled` | 1 | Simulate splashes. |
| `spacing` | 0.05 | Metres between the water's particles at rest (applies once no water is in the air). |
| `maxParticles`, `maxSpray` | 32768, 16384 | Water and spray particles in all splashes. |
| `lifetime` | 4 | Seconds a splash lasts at most. |
| `speed`, `amount` | 1, 1 | Scale of the launch speeds and of the water a splash throws. |
| `viscosity`, `surfaceTension`, `cohesion`, `vorticity` | 0.001, 0.00704, 0.0704, 10 | PhysX's PBD water material. |
| `sprayThreshold`, `sprayLifetime` | 60, 1.2 | The water's kinetic energy from which it sheds spray, and the spray's life in seconds. |
| `collision` | 1 | Collide with the scene around each splash. |
| `surface` | 1 | Draw the water as one surface around its particles, not a drop each (applies once no water is in the air). |
| `surfaceDistance` | 2 | From a particle's centre to the surface, in fluid rest offsets (half the spacing). |
| `surfaceAnisotropy` | 5 | How far a particle stretches along its neighbours (sheets and streams). |
| `surfaceSmoothing` | 4 | Taubin smoothing passes over the surface. |
| `surfaceMaxTriangles` | 262144 | The surface's triangles at most. |
| `dropScale`, `sprayScale` | 1, 1 | The drawn drops' and flecks' size. |
| `sprayColor.r`, `.g`, `.b` | 0.8, 0.82, 0.85 | The spray's tint (its transmittance over 5 cm). |

The developer panel's Sky & effects tab has a **Physics** section with these,
the statistics, an **Explode** button (an explosion in front of the camera)
and a **Splash** button (a splash of the chosen kind ahead of the camera, on a
surface below it).

## Testing

- `tests/scene/physics.cpp`: validation, lifetimes, budgets, sources and
  groups, splashes, the emission table.
- `tests/physics/flow_volume.cpp`: boxes, coarsening, glows, light, the
  scene's triangles, NanoVDB refusal.
- `tests/physics/splash_launch.cpp`: each kind's launch above the surface,
  no two particles closer than the spacing, budget, seed.
- `samples/remix-cornell`: `EXPLODE=N` starts an explosion on the floor at
  frame N and prints the statistics; `REMIX_FLOW_PROFILE=1` prints the
  step's CPU phases and each gathered site.
- Any host: `REMIX_SPLASH_TEST=<seconds>` asks for a test splash at that
  interval (cycling the kinds; the log line gives the last statistics),
  `REMIX_SPLASH_TEST_SHOTS=<folder>` captures each 0.3 s and 0.8 s after it
  starts, `REMIX_SPLASH_PROFILE=1` prints a splash job's phases when it takes
  over 10 ms.

## Build

- **Flow**: `-Dflow=auto` (default) builds it when `third_party/physx/PhysX`
  is checked out (`git submodule update --init third_party/physx/PhysX`; no
  recursive update is needed). Its HLSL is compiled at build time on the host
  by `scripts/shaders/flow.py` with the pinned slang; the generated headers
  serve the Windows cross build too.
- **PhysX CPU libraries**: `scripts/common/build-physx.py --output PREFIX
  [--toolchain clang-cl-xwin.cmake]` builds them static and release from the
  submodule, without its CUDA projects but keeping GPU support
  (`scripts/common/physx-compile.sh` undoes PhysX's `DISABLE_CUDA_PHYSX`);
  `-Dphysx_root=PREFIX` (`-Dphysx=auto`) links them.
  `build-windows-remix.py` does both for Windows.
- **PhysXGpu** (CUDA 12.8, Turing and newer): `scripts/linux/build-physx-gpu.sh`
  builds `libPhysXGpu_64.so`, in NVIDIA's CUDA image through podman where no
  CUDA 12.8 toolkit is installed; `.github/workflows/physx-gpu.yml` builds it
  and `PhysXGpu_64.dll` (MSVC and nvcc on Windows). About 300 MB, nearly all
  of it the CUDA code for each GPU generation PhysX lists. It goes beside the runtime:
  `build-windows-remix.py --physx-gpu PATH` (or `_work/deps/xwin/physxgpu/`)
  copies it into the dist.

Flow and PhysX are linked statically and export nothing. Not on Metal.

Under Proton, CUDA needs a Wine `nvcuda.dll` that relays to the Linux driver:
Proton's own is a stub, so without one the splashes are off there. SveSop's
nvidia-libs provides one: link its `x64/nvcuda.dll` as the prefix's
`system32/nvcuda.dll` and set the prefix's `nvcuda` DLL override to `native`
(Proton sets it `disabled`).
