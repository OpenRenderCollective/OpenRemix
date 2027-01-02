# Particle systems

A host attaches a particle system to an instance with
`remixapi_InstanceInfoParticleSystemEXT`: the instance is the emitter, its
material the particles' picture. `rtx.native.particles.systems` (0/1, default
0; the Sky tab's **The game's particles**) draws them: smoke, dust, fire,
sparks and debris that the scene lights. Off, an emitter is a plain instance,
at the cost it had. They need the path tracer, hardware ray queries
and `particles.enabled` (default 1).

| Setting (`rtx.native.`) | Default | |
|---|---|---|
| `particles.systems` | 0 | Draws the systems attached to instances. |
| `particles.systemLightScale` | 2 | Scale of the scene's light on a particle (see "Light"). Glow is not scaled. |
| `particles.systemLightInterval` | 4 | Frames in which each cell of that light is traced once (1-64). Fog, where there is some, uses its own `volumetricUpdateInterval`. |
| `particles.systemLightSparse` | 1 | Keeps that light fresh only around particles. 0: everywhere alike. |
| `particles.reflections` | 0 | Shows the particles in shiny surfaces. |
| `particles.timeScale` | 1 | Speed of the particles' motion and life. Births follow real time, as in RTX Remix. |
| `particles.budget`, `particles.spawnBudget` | 65536, 8192 | The most particles alive and the most born in a frame, past which births are dropped evenly. The preset emitters (rain, snow) have as many of their own. |
| `pathtrace.glowDisplayLevel` | 0 | The most a particle's glow shows, in units of display white after exposure (0: no limit). |

## How it runs

`scene/particle_systems.cpp` (CPU, no Vulkan), `particles/systems.cpp`,
`particles/shaders/systems*`.

1. **Grouping.** Instances with the same material, blending and curves share a
   system, however many a host draws (at most 256 at once). Scale, speed, life
   and place belong to the particle, so emitters that differ only in those are
   one system too. A system ends when its last particle does.
2. **Birth.** Each Present turns the frame's emitters into particles on random
   points of their triangles. An emitter asks for its rate times the frame's
   length, and the fraction is drawn by chance, so an emitter that lives for a
   single frame gives the right number on average.
3. **Motion.** One indirect dispatch over the pool: gravity, drag, turbulence,
   attractor, and one ray per colliding particle and frame against the scene
   (two more where it hits).
4. **Order.** A counting sort by depth over 8192 depths, far to near, all
   systems together.
5. **Drawing.** One indirect draw at output resolution after upscaling, tone
   mapped like the frame. No motion vectors, no denoising, nothing for the
   upscaler to smear. Edges fade over 25 cm where they meet surfaces.

## Colour

A particle's colour multiplies its picture. With a picture in an sRGB format
the colours are linear; with any other format, or without a picture, they are
display-encoded (gamma 2.2). RTX Remix reads them the same way. This holds for
every key of the smallest and largest colour, in the picture and in
reflections. Opacity is never encoded.

## Light

A particle takes the mean light arriving where it is from the path tracer's
volumetric cells ([volumetrics.md](volumetrics.md)): sun, sky, lamps and
bounces, each with its own visibility rays. In a dark tunnel smoke is dark but
near a lamp. One lookup a particle, so the cost of the light is that of the
cells and does not grow with the number of particles or the pixels they fill.
Without fog the cells are 32 a side in four levels from half a metre; they are
kept while a system lives and for two seconds after. A particle's light follows
its place over about a seventh of a second and a new one starts with the light
of its place.

`systemLightScale` is how much of that mean light a white particle sends to the
camera. The mean does not say where the light comes from, so one number has to
stand for all cases. For a white, matt surface:

| The light comes | It sends back |
|---|---|
| evenly from all around (fog, an overcast sky) | 1 x the mean |
| from one side (sun, a lamp), and the surface faces it | 4 x |
| from one side, averaged over every way the surface can lie | 2 x |

The default is the last: smoke and dust are many small pieces that lie every
way. It is exact for none of them and right within a factor of two for all
three. For a game whose smoke looks too bright under an even sky, set it
towards 1.

With `systemLightSparse` each particle asks for the cells it reads, where it is
and where it will be in a quarter of a second. Those are lit once in
`systemLightInterval` frames, as all are without it, and every frame until they
hold their eight samples. The others are lit seldom, so that a new particle
finds some light: once in 16 frames in the coarsest level, 32 in the next, 64
in the two finest. A few sparks need about a seventh of the samples, a street
full of smoke about a fifth. It does not apply while fog is marched or `LIT`
sprites are drawn, which read cells without asking.

Until the cells are lit (their pass compiles) particles get the sun and sky
without shadows. The light is the same from all sides: no bright rim against
the sun, and one particle does not shade another or the ground.

## Glow

A material's emission is a particle's glow. It is exposed, capped at
`rtx.native.pathtrace.glowDisplayLevel` with its hue kept, and tone mapped as
a strength that the particle's colour then multiplies, so a strong orange stays
orange. Glowing particles are not light sources: a host gives a fire one lamp,
which also lights the smoke around it.

## Reflections

The sort pass also adds every particle's light and opacity to a grid of
64 x 32 x 64 cells of 1.5 m around the camera, and notes the box that holds
any. One pass over the screen marches that box along the mirror direction of
each pixel with roughness under 0.65, in up to 32 steps, up to the distance the
path tracer's reflection travelled. It works with every denoiser and upscaler:

- **Ray Reconstruction** gets the particles in its input frame. They hide the
  share the reflection has of the pixel, taken from the albedo guides, as
  diffuse and reflected light are one image there. Albedo, normal and motion
  stay the surface's; the specular hit distance moves towards the particles by
  as much as they hide what is behind them.
- **NRD, or no denoiser** (with TAA, FSR, XeSS or DLSS Super Resolution): the
  particles are laid over the reflection when the denoised frame is composed.
  They hold no noise, so NRD never sees them, and its hit distance, motion and
  albedo stay the surface's: it can neither smear them nor filter them away.
  How far the reflection reaches is read from REBLUR's own denoised hit
  distance. TAA and FSR keep less history where particles change a pixel.

Where a mesh's smooth normals turn away from the camera (thin folds, rims) the
path tracer has no reflection; the particles show there as on a surface seen
edge on, at the distance of a neighbouring pixel's reflection.

A particle that touches a surface is drawn over it already, so the first 1.5 m
of a reflection fade in; the coarse grid would show it there a second time.
Reflections show only what the last frame drew: none while the particles'
passes compile or after they are gone.

Limits:

- Soft shapes, not single particles: a grid cell is 1.5 m, and what is further
  than 48 m to the side, or 12 m below and 36 m above, does not show.
- The grid is the previous frame's.
- Plane mirrors traced as primary surfaces show the particles in front of the
  mirrored surface; curved ones, blended glass and screens do not.
- Without Ray Reconstruction a lamp's direct highlight is not dimmed by smoke
  before it.
- Rough surfaces' hit distance ends at REBLUR's range (about 10 m at roughness
  0.35): smoke behind a wall further away than that can show in them.
- Raw frames (no denoiser, TAA or upscaler) and accumulation show none.

## Cost

GPU timings (`rtx.native.gpuPassTimers`): *Particles: systems* (with *move and
light* and *sort and fill the reflection grid*), *Particles: draw systems*,
*Particles: reflections*, and *Volumetrics: light the medium's cells* for their
light. Every ten seconds the log says how many looks and particles live, how
many were dropped and where their light comes from.

At the default budget of 65536: 8 MiB of particles, 0.25 MiB of order, 3 MiB
for the reflection grid, 4.5 MiB of cells.

## Not supported

`maxNumParticles` per emitter (the pool and the spawn budget limit),
`useSpawnTexcoords`, `initialVelocityFromMotion`, keys of the largest velocity
after the first, retained instances as emitters, more than 32 different
textures at once (later ones take the first), Metal, and eyes of their own in
OpenXR.
