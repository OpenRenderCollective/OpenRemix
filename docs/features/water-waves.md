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
  Every ray, and the raster primary pass, then takes the mesh where it stands
  in and the flat surface elsewhere (`shaders/water_waves.glsl` waterShows).
  The mesh lies level along the rim of what it covers, where the two meet.

A body of water takes 44 MB of video memory, given back some seconds after it
is out of reach. It needs hardware ray queries, and is off while accumulating.
The camera's underwater medium still begins at the flat surface.

## Settings (`rtx.native.pathtrace.`)

| Setting | Default | |
|---|---|---|
| `waterWaves` | 1 | Simulate waves. |
| `waterWaveCell` | 0.015 | Metres a cell of the finest window (15 m wide; the others 31, 123 and 492 m). |
| `waterWaveStrength` | 1 | How strongly things disturb the water. |
| `waterWaveDamping` | 0.3 | How soon it calms, 1/s; ripples sooner, swell later. |
| `waterWavePlayer` | 1 | The camera makes waves as a player standing there. |
