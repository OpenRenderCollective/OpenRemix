# Water waves

The path tracer simulates waves on the water near the camera (within 100 m, up
to three bodies of water at once). The surface rises and falls: waterlines and
shores move with it, and it shows in reflections, refraction and caustics.
Visual only: nothing is pushed by the waves.

Water is recognised by its material: a translucent body with Source's water
normals (`remixapi_MaterialNormalEncodingEXT` 5), on level triangles.

## What makes waves

- Anything opaque that moves in or out of the water: at each cell a ray goes
  down from the surface; from inside a closed object it meets the hull's far
  side, that deep below the water. How that depth changes pushes the surface.
  Things blended or cut out by alpha do not count, nor things smaller than two
  cells: 3 cm within 7.5 m of the camera, 12 cm within 15 m, 50 cm within 60 m.
- The player, for whom the camera stands (`waterWavePlayer`).
- Explosions at the surface (`remixapi_CreateExplosionEXT`).
- Splashes a host reports (`remixapi_EmitVolumeSourcesEXT` with
  `REMIXAPI_VOLUME_SOURCE_SPLASH_EXT`, while the capabilities have
  `WATER_SPLASHES`): bullets, which are never in the scene.

Static ground and walls return the waves; shallow water slows them.

## Foam and spray

- Water whitens where something churns it, under an explosion or a splash,
  where a wave is steep enough to break, and where water moves on a shore. Thick
  foam thins in some seconds; what is left opens into a lace that lingers. It lies in
  the simulation's cells beside the height, and is drawn as an opaque white
  surface with a procedural pattern (`water_waves.glsl` waterFoam), for camera
  rays, the raster primary pass and mirror reflections. The bounce passes leave
  foam out altogether, also from their shadow rays (waterCaustic): its code there
  cost 1 to 2 ms a frame. It shades what lies below.
- Drops fly up from the same places: 8192 a body, the oldest reused, simulated by
  `water.comp` (fly) and placed by `vertex-skin.comp` as small octahedra drawn out
  along their way. The raster primary pass alone draws them (`rasterPrimary`); no
  ray meets them (`InstanceInput::rasterOnly`), so they show in no reflection
  and cast no shadow. Rays through a refitted structure of thousands of
  scattered drops took long enough to lose the device.

## How

- `scene/water.h` finds the bodies of water, and adds to the frame's draws a
  mesh for each that follows the camera: three nested rings, 8 cm between
  vertices out to 5 m, 32 cm to 20 m, 1.28 m to 82 m. A mask (128 x 128 cells
  over the body) says where the water is whole.
- `shaders/water.comp` (`pathtrace/water.cpp`) simulates a height field in four
  windows around the camera, each with cells four times as large as the one
  before: 1024 cells a side, then 512. Gravity acts through the surface's
  vertical derivative, a 13 x 13 convolution (Tessendorf's iWave), so waves of
  different lengths run at their own speeds: rings disperse and a moving object
  draws a V. Tiles of 8 x 8 cells sleep where the water is level; there the
  scene is looked at every fourth frame.
- `shaders/vertex-skin.comp` places the mesh's vertices on last frame's waves.
  Camera rays and the raster primary pass take the mesh where it stands in and
  the flat surface elsewhere (`shaders/water_waves.glsl` waterShows). Bounce,
  reflection and shadow rays pass the mesh and meet the flat surface, shaded
  with the waves; one that starts in a trough or a crest does not cross the
  surface between it and the flat one (waterCrossed).
  The mesh lies level along the rim of what it covers, where the two meet.

A body of water takes 44 MB of video memory, given back some seconds after it
is out of reach. It needs hardware ray queries, and is off while accumulating.

Before foam and spray, measured in gm_construct's lake on an RTX 5070 (960x540 to 1920x1080, the
mean frame with the waves on against off): 0.7 ms looking away, 1.8 to 2.5 ms
calm, 2.0 ms wading, 2.7 to 3.5 ms with barrels towed through it. The
simulation is 0.2 to 0.6 ms of that; the rest is tracing.
Foam and spray add to the whole frame, against the build before them: 0.6 ms
looking away, 0.8 ms calm, 1.2 ms wading, 1.7 to 2.3 ms with barrels, and about
5 ms (+-4) with an explosion a second. (Single frames of the indirect pass
that took twice as long, with the waves off too, were the test machine's
60 Hz virtual display cutting in on frames over 16.7 ms.)
With all of the water out of view its meshes, which only the camera meets, are
left out and every second frame simulates: 0.4 ms in place of 0.8.
The camera's underwater medium still begins at the flat surface.

## Settings (`rtx.native.pathtrace.`)

| Setting | Default | |
|---|---|---|
| `waterWaves` | 1 | Simulate waves. |
| `waterWaveCell` | 0.015 | Metres a cell of the finest window (15 m wide; the others 31, 123 and 492 m). |
| `waterWaveStrength` | 1 | How strongly things disturb the water. |
| `waterWaveDamping` | 0.3 | How soon it calms, 1/s; ripples sooner, swell later. |
| `waterFoam` | 1 | How much foam; 0: none. |
| `waterSpray` | 1 | How much spray; 0: none. |
| `waterWavePlayer` | 1 | The camera makes waves as a player standing there. |
