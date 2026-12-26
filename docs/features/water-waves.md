# Water waves

The path tracer simulates waves on the water nearest the camera (within 40 m).
They bend its normal, so they show in its reflections, its refraction and its
caustics. Visual only: nothing is pushed by them, and the surface itself stays
flat (its edges do not rise).

Water is recognised by its material: a translucent body with Source's water
normals (`remixapi_MaterialNormalEncodingEXT` 5), on level triangles. One
surface height is simulated at a time.

## What makes waves

- Anything opaque that moves in or out of the water: at each cell a ray goes
  down from the surface; from inside a closed object it meets the hull's far
  side, that deep below the water. How that depth changes pushes the surface.
  Things smaller than a cell or two, blended or cut out by alpha do not count.
- The player, for whom the camera stands (`waterWavePlayer`).
- Explosions at the surface (`remixapi_CreateExplosionEXT`).
- Splashes a host reports (`remixapi_EmitVolumeSourcesEXT` with
  `REMIXAPI_VOLUME_SOURCE_SPLASH_EXT`, while the capabilities have
  `WATER_SPLASHES`): bullets, which are never in the scene.

Static ground and walls return the waves; shallow water slows them.

## How

`pathtrace/water.cpp`, `shaders/water.comp` and `shaders/water_waves.glsl`: a
height field in two windows of 512 x 512 cells that follow the camera, the
second with cells four times as large. Gravity acts through the surface's
vertical derivative, a 13 x 13 convolution (Tessendorf's iWave), so waves of
different lengths run at their own speeds: rings disperse and a moving object
draws a V. About 13 MB of video memory. It needs hardware ray queries, and is
off while accumulating.

## Settings (`rtx.native.pathtrace.`)

| Setting | Default | |
|---|---|---|
| `waterWaves` | 1 | Simulate waves. |
| `waterWaveCell` | 0.04 | Metres a cell of the fine window (20 m wide; the coarse one 82 m). |
| `waterWaveStrength` | 1 | How strongly things disturb the water. |
| `waterWaveDamping` | 0.3 | How soon it calms, 1/s. |
| `waterWavePlayer` | 1 | The camera makes waves as a player standing there. |
