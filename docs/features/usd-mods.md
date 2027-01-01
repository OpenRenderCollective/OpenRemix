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
them. Under budget nothing is evicted. Materials of scene instances are kept, because instance replay
does not report use.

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
