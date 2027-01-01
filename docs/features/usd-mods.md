# USD mods

Replacements in `rtx-remix/mods/*/mod.usda` load the way RTX Remix loads them: once, when the game
starts, with a progress line in the bottom left of the screen. The game draws its own assets until
every replacement is ready. From then on a replacement draws from the first frame its mesh does.

## The load

All of it runs off the Present thread (`usd/mods.cpp` `parse`):

1. **Opening USD.** A mod's layers open on several threads, each with its asset paths anchored and
   its references pointed at private copies, so nothing on disk changes.
2. **Meshes.** Every mesh composes on several threads (`ComposeScope::meshSink`), with its identical
   corners welded and identical geometry held once (`PreparedMeshes`). A PointInstancer's prototype is
   composed, welded and hashed once however many points it has (`ComposedMesh::copies`). Geometry goes straight to
   `scene::Surface`, never through JSON, and stays in host memory as RTX Remix keeps it; the renderer
   uploads what is drawn. The USD stage is released when the load ends.
   Surfaces with the same geometry and different materials hold its vertices and indices once in
   main memory (`scene/shared_array.h`); equal ones are found by a hash and then a full comparison.
   One that gets other vertices while the game runs has its own from then on.
3. **Materials.** Replacements, lights and materials are read into small tables.
4. **Textures.** Only each file's mips up to 128 pixels are read (`scene::loadTexturePreview`); a
   mipped block-compressed DDS needs just its end. Textures that lights use are read whole.

The instances of all replacements are laid out during the load too (`prepareMod`), as a mod can have a
million. The Present thread then creates materials and meshes for at most a few milliseconds a frame
(`Submission::publish`), and the whole set takes effect at once. What it replaces is taken apart in the
same small steps (`Submission::dismantle`), and its geometry is freed on another thread.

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

A `mod.usda` of up to 64 KiB counts by what it says, not by when it was written, and each version of
it has a cache file of its own. So a game or a tool can choose a mod's layers by rewriting a small
`mod.usda` that only lists them, and coming back to an earlier choice reads that choice's cache.

A file is used only while the units are the same and every file the mod depends on, absent ones
included, has the time and size it recorded. Anything else, a damaged file included, means loading
from USD as if it were not there.

It also stays valid across builds of the runtime. So a change to how a mod is read, or to what is
stored of it, must raise `format` in `usd/mod_cache.cpp`, or old files go on being used.

It is written in the background, after a reload under a running game too, unless one of the mod's
files changed in the two seconds before that load began.
It takes at most about as much disk as the mod's geometry in memory, less where the same surface occurs
with several materials (stored once), and is left out if that would leave under 10 GiB free. Deleting it
is always safe. `OPENREMIX_USD_CACHE=0` turns it off.

A mod whose small `mod.usd*` names other layers each time (one per level, say) has a file for each choice.
`rtx.native.scene.modCacheMaxMB` (default 16384, that is 16 GiB; developer panel: **Disk space for
prepared mods**) limits what all of them take together; 0 keeps none. When it is passed, the files unused
the longest are removed. Reading a file sets its time, so the order does not depend on whether the file
system notes the last access. Removed too:

- files that are damaged, or of a version this one no longer reads
- what a crash left of a write, once nothing has been added to it for ten minutes

This happens in the background, at the start, after a file is written and when the limit changes. A file
some program is reading or writing stays, so two games can share the folder. A file that alone is over the
limit is not written. What was removed, and why, goes to the error output.

## Streaming

A material starts on its textures' low mips. The first time a draw resolves to it
(`Material::streamUse`), its whole files decode on a background thread and the material moves to
them, at most 32 MiB of new textures a frame so uploads spread out (`Submission::service`).

When the process nears its video memory budget (over 90% of `VK_EXT_memory_budget`), materials not
drawn for 300 frames return to their low mips, which frees their whole files once nothing else uses
them. Under budget nothing is evicted. Materials of scene instances are kept, because instance replay
does not report use.

## Reloading

A change to a mod's files loads that mod again. The others are kept as they are, on the graphics card
too: a mod is kept while every file it depends on has its time and size (a small `mod.usd*` counts by
what it says, so a game may write the same text again) and the units are the same. The Mods tab's
Reload repeats the whole load. The previous set stays active until the new one is ready. A mod that
fails to parse keeps the previous set and reports why.

Files that changed while they were being loaded make their mod load again. A mod that only names other
files than before does not (`usd/mod_stamps.h`).

## Measuring

`remix-usd-mods-probe <mods directory> [meters per unit] [up axis]` (built with the USD tests) loads
a mods directory without a GPU and reports each stage's time, memory, and the slowest frame boundary.
