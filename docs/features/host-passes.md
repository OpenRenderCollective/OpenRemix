# Host passes

A host hands the runtime screen-space passes with its own shaders
(`remixapi_SubmitHostPassesEXT`, `remixapi_HostPassEXT` in
`public/include/remix/remix_native_ext.h`): post-processing, overlays, or its
whole HUD. `runtime/host_passes.cpp` replays the list on every frame until the
host submits the next one.

## Where they run

1. Draws on `REMIXAPI_HOST_TARGET_SURFACE_PAINT_EXT`: within the path tracer's frame.
2. All others: on the finished picture, with the path tracer's effects in it.
3. Those flagged `REMIXAPI_HOST_PASS_HUD_EXT`: after frame generation has taken
   its picture without a HUD, after the particles and the runtime's own HUD
   layer, at the window's size whatever the upscaler. In HDR10 they are shown at
   the UI brightness. Frame generation keeps their pixels instead of moving them.

OpenXR's UI quad and Metal do not know the flag. On Metal the passes run at 2,
and not at all while frame generation interpolates. The statistics' `passFlags`
say what a runtime knows.

## Pipelines

A pass whose pipeline is still compiling is left out of that frame. For a menu
or a HUD that is a missing part, so the host names its draws ahead with
`remixapi_PrepareHostPassesEXT` and submits them once that says ready. It never
waits: the pipelines are requested by the next frame and compiled by the
pipeline service's workers. When the frame's format changes (HDR switched on or
off) they are requested again, and ready is 0 until they are there.

## Cost

Each of 2 and 3 copies the frame out and back once when it has passes. Draws on
the frame that follow each other share one render pass without a barrier between
them (`sharesRenderPass`), as long as none samples the frame, the depth
attachment stays the same and no copy, clear or other target comes between.
Every draw takes a descriptor set and its own copy of its vertices and constants.
