# USD mods

Replacements in `rtx-remix/mods/*/mod.usda` load the way RTX Remix loads them: once, when the game
starts, with a progress line in the bottom left of the screen. The game draws its own assets until
every replacement is ready. From then on a replacement draws from the first frame its mesh does.

## The load

All of it runs off the Present thread (`usd/mods.cpp` `parse`):

1. **Opening USD.** A mod's layers open on several threads, each with its asset paths anchored and
   its references pointed at private copies, so nothing on disk changes.
2. **Meshes.** Every mesh composes on several threads (`ComposeScope::meshSink`), with its identical
   corners welded and identical geometry held once (`PreparedMeshes`). Geometry goes straight to
   `scene::Surface`, never through JSON, and stays in host memory as RTX Remix keeps it; the renderer
   uploads what is drawn. The USD stage is released when the load ends.
3. **Materials.** Replacements, lights and materials are read into small tables.
4. **Textures.** Only each file's mips up to 128 pixels are read (`scene::loadTexturePreview`); a
   mipped block-compressed DDS needs just its end. Textures that lights use are read whole.

The Present thread then creates materials and meshes for at most a few milliseconds a frame
(`Submission::publish`), and the whole set takes effect at once.

## Fire, smoke and steam

A mod places emitters of the runtime's fluid effects ([physics effects](physics.md)): an `Xform`
under a mesh or light replacement that authors `openremix:flow:kind`. Each instance of the asset that
is drawn has its own, and they move with it. RTX Remix ignores them.

```usda
over "mesh_0123456789ABCDEF" {
    def Xform "Fire" {
        token openremix:flow:kind = "fire"
        float openremix:flow:radius = 12
        double3 xformOp:translate = (0, 0, 20)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
}
```

| Attribute | Type | Default | |
|---|---|---|---|
| `openremix:flow:kind` | token | | `fire`, `smoke` or `steam`; makes the prim an emitter. |
| `openremix:flow:radius` | float | 10 | The burning spot's, or the opening's the smoke leaves by; stage units, scaled with the prim. |
| `openremix:flow:strength` | float | 1 | 0 to 4: how fiercely it burns, how thick the smoke is. |
| `openremix:flow:shade` | float | smoke 0.3, steam 1 | 0 (black) to 1 (white). |
| `openremix:flow:velocity` | float3 | 0 | How fast it leaves, stage units a second along the prim's axes (a jet). |
| `openremix:flow:distance` | float | 40 | Metres from the camera within which it works. |
| `openremix:flow:enabled` | bool | true | |

The 12 emitters nearest the camera work at once. Scenes loaded through `remix_usd_ext.h` have them too.
The developer panel's Mods tab turns a mod's off.

## Painted point colours

A mesh's `displayColor` is linear. It is encoded for display once as it is packed, because the
renderers read a vertex colour as display encoded. A mesh with painted colours has its texture
multiplied by them, unless its file sets a `textureColorArg2Source` other than none.

## Distance of PointInstancer copies

A PointInstancer prim can say how far its copies draw, with two attributes that Remix Plus reads too:

- `float remix:cullingRadius`: copies farther than this from the camera are not drawn. 0, or no such
  attribute, draws all of them.
- `float remix:fadeStartRadius`: from this distance on they thin out towards `remix:cullingRadius`, each
  copy leaving at a distance of its own. 0, or no such attribute, ends them all at the radius.

Both are in the host's world units. A copy that is not drawn is missing from reflections and shadows too.

A replacement whose own file is missing (a reference or payload under `mesh_<hash>` that is not on disk)
and that has no mesh or light without it is not applied: the game's mesh keeps drawing, and the mod's
warnings name the file. It is read as soon as the file is there. A replacement that is empty without a
missing file is a mesh the author took away, and hides the game's. A cache file written before this rule
keeps what it had until a file of the mod changes.

## Height maps

An opaque AperturePBR material's `inputs:height_texture`, `inputs:displace_in` (default 0.05) and
`inputs:displace_out` (default 0) reach the runtime as RTX Remix reads them, and a capture writes them
back. A partial override that authors any of the three replaces the game material's height and depths.
The path tracer displaces such surfaces with SCCR when `rtx.displacement.mode` is on
([SCCR displacement](sccr-displacement.md)).

## The cache

A load that takes over two seconds leaves what it made in `openremix/cache/usd/<hash>.bin`, beside
the pipeline cache and one file per mod (`usd/mod_cache.h`). The next start reads that instead of
the mod's USD. HL2 RTX's mod goes from 14 s to under 5 s, with its geometry byte for byte the same.

A file is used only while the runtime's file, the units and every file the mod depends on, absent ones
included, have the times and sizes it recorded. Anything else, a damaged file included, means loading
from USD as if it were not there.

It is written in the background, and not after a reload caused by a change to the mod, so saves while
editing one do not rewrite gigabytes.
It takes about as much disk as the mod's geometry in memory, and is left out if that would leave under
10 GiB free. Deleting it is always safe. `OPENREMIX_USD_CACHE=0` turns it off.

## Streaming

A material starts on its textures' low mips. The first time a draw resolves to it
(`Material::streamUse`), its whole files decode on a background thread and the material moves to
them, at most 32 MiB of new textures a frame so uploads spread out (`Submission::service`).

When the process nears its video memory budget (over 90% of `VK_EXT_memory_budget`), materials not
drawn for 300 frames return to their low mips, which frees their whole files once nothing else uses
them. Materials of scene instances keep theirs until the last such instance is gone.

With `rtx.native.scene.modTextureIdleSeconds` above 0 (developer panel: **Free unused mod textures
after**) they also go under budget, once nothing has drawn the material for that long, four materials
every eighth frame. Otherwise each level of a game adds its textures to the ones before until memory is
short. A material drawn again reads its files again and shows the low levels until then.

## Reloading

A change to a mod's files, or the Mods tab's Reload, repeats the whole load. The previous set stays
active until the new one is ready. A mod that fails to parse keeps the previous set and reports why.

A mod's own `mod.usd*` is looked at about ten times a second, all other files as often as looking at
them takes little of the time (every 0.1 to 5 s). So a game that rewrites a `mod.usda` is answered soon,
however many files the mod has.

## Switching everything off and on

`rtx.enableReplacementAssets` (RTX Remix's name; on by default; **Mods → Enable mods**) switches what
all mods replace and add: meshes, materials, textures and lights. It works in a running game, from the
next frame on, for everything at once. The mods stay loaded and go on following their files, so nothing
is read again.

## Loading screens

`remixapi_GetLoadingModCount` (`remix_usd_ext.h`, the same function as in Remix Plus) says how many mods
load, or are about to because a file changed. A host keeps its loading screen up until it is 0. The
textures of a mod come in whole when they are first drawn and do not count.

It always comes to 0 (`usd/load_watch.h`): a mod that cannot be read has finished, a load that stands
still for 2 minutes or goes on for 15 is no longer counted, nor is any while no frame ended for 30 s.

## Measuring

`remix-usd-mods-probe <mods directory> [meters per unit] [up axis]` (built with the USD tests) loads
a mods directory without a GPU and reports each stage's time, memory, and the slowest frame boundary.
