# Blood splatter

Blood that flies from a hit, splatters over the walls and floors it meets, runs
and dries, in place of a game's flat decals. Path tracing with hardware ray
queries; off while accumulating.

## API (`public/include/remix/remix_physics_ext.h`)

| Call | |
|---|---|
| `remixapi_GetPhysicsCapabilitiesEXT` | `SPLATTERS`: blood is drawn. Without it, leave the game's own decals. |
| `remixapi_CreateSplatterEXT` | A hit: the stain's middle and normal, the wound (`origin`; the position again: not known), half the size of the game's decal, an amount, the linear colours of a film and of a pool, a seed. `SETTLED`: made before it was seen: it lies there at once, dry within seconds. |
| `remixapi_GetSplatterStateEXT` | `PENDING`, `PLACED`, `FAILED` (no still surface there: show the game's decal) or `GONE`. |
| `remixapi_ClearSplattersEXT` | All of it gone. |
| `CANVAS` (`SPLATTER_CANVASES`) | Blood on something that moves: a square that the host draws itself, as an alpha-blended decal over texture coordinates 0..1, with the material of `remixapi_GetSplatterMaterialEXT`. `remixapi_TurnSplatterEXT` says which way is down on it, `remixapi_DestroySplatterEXT` ends it. At most 128. |

## How

- `scene/blood.cpp`, on a thread of its own for each hit: a splash's drops
  (gobs, strings of drops, fine spatter: `bloodPattern`) are thrown from the
  wound at the still scene around it (`bloodScene`: the static set, without
  glass, water, sky and decals). Each lands where its ray meets a surface.
- A tile is a square of a plane, 248 texels of 2 mm a side and a rim of 4,
  with a decal clipped from the scene's own triangles, so blood never hangs
  past an edge, and follows ground that is not flat. Hits on one place share
  tiles: many stains are one layer of paint.
- `shaders/blood.comp` (`pathtrace/blood.cpp`) keeps how thick and how wet the
  blood of each cell is. Drops are stamped in as they land. Blood stays where
  it struck but for what is too much there, which breaks loose in a few narrow
  channels that wander down the wall, leaving a film. Then it dries.
- Each frame the GPU reports which tiles still move and where blood wants to go
  on (`BloodReport`, some frames later). `BloodPatches::follow` makes the tile
  beside, or, at a wall's foot, that of the floor there (`findFoot`), which the
  wall's columns then feed (`BloodFeed`) and where it spreads into a pool. A
  tile whose blood lies still costs no more simulation.
- What it looks like is painted as a smooth surface through the cells (cubic
  B-splines), its outline cut at a height of that surface: colour and cover at
  two texels a cell, normal and roughness at one, six levels each. They are
  written to a buffer and copied into the textures of the tile's material
  (`scene::Texture::gpuWritten`). No tracing shader knows of blood: a dry stain
  costs what any decal does.
- A canvas is a tile without a place in the world: all of its drops lie there
  at once, and gravity along it follows the host's calls.
- Drops in the air are octahedra that `vertex-skin.comp` places on their arcs,
  drawn by the raster primary pass alone, as the water's spray is: no ray
  meets them, so they show in no reflection and cast no shadow.
- The colour is a share of how light the surface below is (`bloodShade`), as
  multiplying decals look: nearly black on dark ground.
- Glossy alpha paint makes a matte receiver reflect (`closest`).

- Tiles that blood may pass between step together: one that stepped alone would
  take what the next never lost. A frame takes at most `mostSteps` steps of
  tiles and paints `mostPaints`; past that the blood is only slower. A cell
  never gives more than it has (`passes`): the shares of its four ways must
  stay under 1, or blood grows out of nothing.

Measured on an RTX 5070 at 960x540 to 1920x1080 in gm_construct, the whole
frame: nothing without blood; twelve dry stains 0.6 to 0.9 ms (as twelve of the
game's decals); twelve hits at once about 2 ms while they run; four wounded
characters, away from walls, 0.7 to 1 ms more than the game's own stains on
them while it is wet, most of it for reflections. 90 hits, 10 explosions and 5
characters shot in 40 s: 3.7 ms of blood at worst. A tile takes about 2.3 MB of
video memory (calculated).

## Limits

- Flying drops land on still surfaces only; on what moves, blood is what the
  host puts on canvases, and it does not run past a canvas's edge.
- A run goes from a wall onto the floor, but not round other edges.
- Past `bloodTiles` the oldest stains fade out; one that shared its tiles with
  a newer one is cut there, softly.

## Settings (`rtx.native.pathtrace.`)

| Setting | Default | |
|---|---|---|
| `blood` | 1 | Blood from the host's hits. |
| `bloodAmount` | 1 | How much, 0 to 4. |
| `bloodFly` | 1 | Its drops are seen to fly. |
| `bloodRun` | 1 | It runs. |
| `bloodDrySeconds` | 45 | How long thick blood stays wet. |
| `bloodTexel` | 2 | Millimetres a texel. |
| `bloodTiles` | 256 | Tiles kept at most. |

SourcePT finds the engine's stains in the triangles that draw them
(`BloodTracker`); `OPENREMIX_PROXY_BLOOD=0` leaves them to the engine.
On models the engine's small stain tells where a character was struck
(`BodyBlood`); the blood goes on a canvas of 40 units laid over the model's own
triangles in its bind pose (`BodyCover`, `drawCovers`), drawn with each part of
the model for as long as the engine draws the stain, so it follows ragdolls and
goes with `r_cleardecals`. Models skinned on the CPU get a canvas on the stain's
own triangles. `OPENREMIX_PROXY_BODY_BLOOD=0` leaves all that to the engine; 1
takes the stains' own triangles everywhere.
