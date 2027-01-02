# Performance overlay

**Alt+H** shows and hides lines of text over the running game: frame rate, frame times, what limits them,
memory and more, after DXVK's HUD. It has no window and takes neither the mouse nor the keyboard; the game
goes on as before. It is off until somebody asks for it. Whether it is on, and everything below, is kept
for the next start.

**Developer panel (Alt+X), Diagnostics, Performance overlay** has a check box for each line, the text's
size, the corner, and the shortcut: click it, then press another one.

Vulkan builds only. The Metal backend has no overlay.

## Lines

| Name | What it shows | Standard |
| --- | --- | --- |
| `device` | the graphics card, its driver, and Vulkan's version | yes |
| `resolution` | the size rendered and the size shown, the upscaler, the renderer | yes |
| `fps` | the last second's frame rate and average frame time; the time 95 % and 99 % of the frames stayed under | yes |
| `frametimes` | the last 240 frames, a bar each, with a line at 16.7 ms; bars above it are orange | yes |
| `gpu` | how long the card worked on a frame, and the share of the time it had work | yes |
| `cpu` | how long a frame took in the game, and how long OpenRemix took to prepare, record and submit it | yes |
| `limit` | the slowest part of the last frames | yes |
| `memory` | the card's memory the game uses, and what the driver allows it; colored from 90 % | yes |
| `scene` | the game's meshes, the objects and surfaces traced (or draws), the lights | yes |
| `textures` | how many are loaded | yes |
| `compiler` | shaders done, of those asked for | |
| `passes` | the ten slowest parts of the newest measured frame on the card | |

## The setting

`rtx.native.hud` shows the overlay without anybody pressing a key, for a game, a mod or a test: names from
the table separated by commas (`fps,gpu,memory`), `full` for all, `1` for the standard ones. DXVK's
`devinfo`, `api`, `gpuload` and `drawcalls` work too. A name there is none of is written to the log once.
Empty by default.

What the player chose comes first. It is in `openremix/state.conf`: `panel.hud` (`auto`: as the setting
says, `on`, `off`), `panel.hudItems` (`auto`, or names), `panel.hudSize` (0.5 to 3), `panel.hudCorner`
(`top-left`, `top-right`, `bottom-left`, `bottom-right`), `panel.hudKey` and `panel.hudModifiers`.

## What the numbers mean

Nothing new is measured except when each picture is handed to the screen. What is not known reads `n/a`.

- A frame's time is the time between two rendered pictures leaving the present call. Generated pictures
  are not in it; the frame rate line gives the rate with them apart.
- 95 % and 99 % are of the last 1024 frames, or ten seconds if that is less. They need 20 and 100 frames.
- The card's and the processor's times are averages over the frames the **Latency** panel keeps (the last
  64), from the same timestamps. Frames that overlap on the card count once.
- "Busy" says that the card had work, not how full it was. A frame that waits for a free picture of the
  screen counts as work, so with V-Sync a busy card may only be waiting; the limit line then says so.
- The game's time runs from the end of one Present to the start of the next. It holds the game's calls into
  OpenRemix, and whatever the game itself waits for.
- OpenRemix's time is recording and submitting, plus the shortest handoff among those frames; the rest of a
  handoff is waiting for the frame before.
- The limit is the card when it is busy for 95 % of the time or more, else the longest of the game's
  frame, OpenRemix's work, the present call and the low latency wait. It is a hint, not a measurement.
- `passes` needs **GPU pass timers** on the same tab. They cost a little themselves, so the overlay does
  not turn them on.

The text is made anew four times a second and the processor, card, limit and memory figures once a second;
the graph moves every frame.

## What it costs, and where it does not show

**The overlay is part of what it measures.** Its lines are built within OpenRemix's part of the
processor's time, and the card draws them with the developer UI. For a comparison of two versions, have it
on in both or in neither. Off, what is left is a check of the setting each frame and of one flag for each
picture.

It is drawn last, at the size shown, with the developer panel: after upscaling. Frame generation gets it as
it gets the panel, as part of the interface and not of the scene.

- Screenshots a game asks for by a path copy the finished picture, interface and all. The overlay is left
  out of the one frame they take, so it goes out for that frame. Generated pictures may still show a trace
  of it then: they are made from the frame before as well.
- The player's own screenshots (Alt+F12) show it, as they show the panel.
