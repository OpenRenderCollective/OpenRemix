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
  it struck but for what is too much there, which breaks loose in a few places
  and runs down, leaving a film; it goes on into the tiles beside. Then it dries.
- What it looks like (colour and cover; normal and roughness; six levels) is
  written to a buffer and copied into the textures of the tile's material
  (`scene::Texture::gpuWritten`). No tracing shader knows of blood: a dry stain
  costs what any decal does.
- Drops in the air are octahedra that `vertex-skin.comp` places on their arcs,
  drawn by the raster primary pass alone, as the water's spray is: no ray
  meets them, so they show in no reflection and cast no shadow.
- The colour is a share of how light the surface below is (`bloodShade`), as
  multiplying decals look: nearly black on dark ground.
- Glossy alpha paint makes a matte receiver reflect (`closest`).

Measured on an RTX 5070 at 960x540 to 1920x1080 in gm_construct, the whole
frame: nothing without blood; twelve dry stains as twelve of the game's decals;
twelve hits at once 1.5 ms while they run. A hundred stains wet at once: up to
3.6 ms of simulation. A tile takes about 1.2 MB of video memory (calculated).

## Limits

- Still surfaces only: not characters, props that move, or doors.
- A run ends where its plane does: it does not go from a wall onto the floor.
- Past `bloodTiles` the oldest blood fades out.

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
