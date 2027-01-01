# Performance log

What a frame costs, on the processor and on the card, and what holds it back.

## performance.log

Written to the profile directory (`REMIX_CONFIG_DIR`, else `openremix` beside
the game) whenever the runtime runs, except for hosts that turn profiles off.
The run before it is kept as `performance.previous.log`. It holds no paths,
user names or window titles; settings that could contain a path are only named.

| Setting | Default | |
| --- | --- | --- |
| `rtx.profile.detailedLogging` | 0 | 1 adds the lines for measuring (Diagnostics tab: **Detailed performance log**) |

| Line | When | What |
| --- | --- | --- |
| `[Start]` | once | Version, card, driver, and what can be measured on this card |
| `[Settings]` | on change | Settings that are not at their defaults; settings that are asked for and not in effect, with the reason |
| `[Perf]` | every 30 s | What limits the frame rate and by how much, frame times, the work done for them, the processor's side, memory |
| `[PerfParts]` | with `[Perf]` | A frame's parts and the parts inside them, how much there was to do, processor time of the two threads that make a frame |
| `[PerfSlow]` | with `[Perf]` | The pictures over 16.7 ms and the slowest 5 %: which parts took how much longer than in the usual picture, largest first |
| `[PerfPasses]` | with `[Perf]` | The card's ten largest passes and the rest, median/95 % |
| `[Spike]` | a slow frame, at most 5 in 30 s (60 when detailed), and always one longer than those | Its cause, its parts, what was new in it, the passes that took longer, processor time |
| `[PerfFrame]` | detailed, every 300 pictures | The same as fields |
| `[PerfGpu]` | detailed, with it | The card's time per pass, `Pass=p50/p95/max`, and what the pass timers cost |
| `[PerfGpuGaps]` | detailed, with it | The time between the passes, by the pass before and after |
| `[SceneStats]` | detailed, with it | The work: instances, lights, bounces, pixels lit, light cache hits and entries, sizes, upscaler, memory. Compare two runs only when these agree |
| `[PerfApi]` | detailed, with it | The host's calls into OpenRemix by name: calls and microseconds a frame, the longest one |
| `[VramGrowth]` | the memory in use grew by 128 MiB, at most every 5 s | How much is in use and allowed by the whole program, and what our own code allocated meanwhile. Growth without allocations is the driver's, an SDK's, or that of a graphics device the host has beside ours |
| `[GpuStall]` | a frame not finished within a second, or a lost device | The last pass the card finished and the last it started, how long ago the frame was given to the card, whether its screen image is there, and one more line when it is over |
| `[Stop]` | no picture for 10 s, once, and again when it is over | Which thread hangs where, or that the game asks for none |
| `[PerfNow]` | the last line, every 2 s | `[Perf]` for the time since the last one. Written over by the next line, so a program that ends without a word leaves its last seconds |
| `[PerfSummary]` | at the end | The whole run |

Lines and fields carry Remix Plus's names where they mean the same.

### What the figures mean

- Frame time is the wall time between two rendered pictures leaving the
  driver's present call. When the screen took them is not measured. Generated
  pictures, pictures shown twice and pictures repeated while shaders compile
  are counted beside it, not in it.
- Every frame counts: `p50`, `p95`, `p99` and `max` are over all of them. Slow
  frames are those over 1.5 times the median, and the time lost is what they
  took beyond it.
- `the card had work` (`gpuBusyEstMs`, `gpuIdle`) is wall time from a frame's
  first command to its last. It does not say that the card was full, and it
  contains a wait for the screen's image, which matters with V-Sync.
- `GPU-bound`: the card had work at least 90 % of the time. Otherwise the line
  names the longest of the processor's side: the game, its calls into
  OpenRemix, the render thread, presenting, or the low latency wait. The
  milliseconds that the busier processor thread worked say how near the other
  limit is.
- The pixels lit are the share the lighting pass is run for (sparse
  rendering's rate). Two frame rates compare only with the same work beside
  them.
- `n/a`: not measured, or it does not apply. It is never written as 0.

### The card's passes

A pass's time runs from the end of the work before it to its own end, on the
card's one queue, without the passes inside it. The detailed level times half
of the frames, in no fixed rhythm. The difference between the two halves is
given as the timers' own cost; with `rtx.native.gpuPassTimers = 1` every frame
is timed and the cost is `n/a`. Passes of one name in a frame are added, and a
frame without a pass counts as 0 for it.

No time is left out: what lies outside every pass is `NoPass`, and what lies
in the path tracer between its passes is `PathTracerBetweenPasses` (in
timings.txt: `Path tracer: barriers, copies, other`). `[PerfGpuGaps]` lists
both by place. Recorded there, without a timer of their own:

| Between | Work |
| --- | --- |
| the start and the first trace | frame constants, layout changes of the images kept from the last frame |
| the light cache's passes | clearing its counters, copying them for the processor |
| the wavefront passes | clearing the queue counters, one small dispatch per bounce that writes the next dispatch sizes, a barrier after each kernel |
| the traces and the denoiser | clears of results that no pass writes in this frame, the exposure's copy for the processor |

A barrier has no time of its own: the wait for the pass before it to end and
for the caches to be written counts to the gap.

`rtx.native.gpuPassTimerParts = 1` (default 0; with `rtx.native.gpuPassTimers`
or the detailed level) puts timestamps around them too: each barrier, fill,
copy and argument dispatch between two passes becomes a row, named by its kind
and the part of the frame it is in (`BarrierIndirect`, `ArgumentsIndirect`,
`FillLightCache`, `CopiesForTheProcessorReadback`; rows of one name are
added). `PathTracerBetweenPasses` is then what is still left, and
`[PerfGpuGaps]` says where. A barrier inside a pass stays that pass's. A row
holds the wait until the work before the barrier is done with its caches; that
the next pass starts on an empty card is in that pass's time. The parts add up
to 160 pairs of timestamps a frame, which cost time themselves: compare
whole-frame times with the setting off.

### When the card hangs

With `VK_AMD_buffer_marker` (`[Start]` says whether the card has it) the
detailed level lets the card write the number of each pass it starts and
finishes into memory that stays readable after the device is lost.
`[GpuStall]` names both, and is on the disk before the program goes on. The
card reads ahead, so the pass that hangs is one of those between the last
finished and the last started. Without the extension only frames with pass
timers can tell, and some drivers return nothing after a loss.

A frame that is "not begun" waits for something. If its screen image is "not
there yet", it waits for the display (the compositor holds the image). If the
image is there, the card does other work first, of this program or another.

### When no picture comes

A watchdog looks four times a second. When a call of `Present`, a frame of the
render thread or the API or queue lock has not come to an end for 10 s, it
writes one `[Stop]` report, and one line more with the length when it is over:

- threads of ours that ended without returning, first and as `FOUND`;
- the render thread's frame: handed over, taken up or finished;
- the frames given to the card, and those known to be finished. The card is not
  asked, because that call could hang as well, so this is the last known state;
- who holds the API, queue, handoff, compile and pipeline store locks, and
  since when;
- every thread: its number, whether it still exists, its last step, what it
  waits for, and how long ago each began.

A game that calls nothing (paused, minimised, loading) gets one line that says
so. That is no fault.

The watchdog has a thread of its own, because the log's writer needs the heap
for its lines. It takes none of the locks it reports on, asks for no memory and
calls neither Vulkan nor the C library's time functions, so it still writes
when the heap itself is what hangs. What it reads is `platform/watch.h`: a new
thread says `watch::Enter here("...")` at the top of its function, a stretch of
work `watch::step("...")`, and `watch::Wait wait("...")` goes around whatever
can block. A thread that is not listed there is only known by its number.

### Slow frames

A frame gets a `[Spike]` line when it took more than twice the running median
and 5 ms more than it. `[Perf]` counts all of them, with the causes and the
time each lost, whether or not they got a line.

The wall time between the two pictures is laid out in parts: what the host's
thread did until the frame began to render (the game, its calls into
OpenRemix, `Present`, mods, the low latency wait), then the render thread's
steps (scene preparation, waiting for the card, for a screen image or for the
queue, recording, submitting, present). `cause` is the part that took the most
beyond its usual time. What no part covers is `not accounted for`; when that
is the largest, the cause is `unknown`.

Every part is given with its usual time (a running mean, which a slow frame
moves only a little), and so are the parts inside it, down to .5 ms:

    recording commands 21.8 (usually 2.5) [surfaces 17.6 (usually 0.4) [laying out the whole static list again 8.9 (usually 0.0), not named 0.6], not named 1.2]

What is in brackets is inside the part before them. The parts in brackets,
`smaller` (those below .5 ms together) and `not named` add up to it. `cause`
follows the largest increase inwards and gives the whole path.

After the parts come:

- `to do in it`: counts, with their usual value. Surfaces written against
  `surfaces in all`, and why (new, moved, another mesh or material, the whole
  list laid out again); meshes, materials and textures made; structures built,
  refitted and compacted; bytes copied. They show whether the work follows
  what changed.
- `the card's passes of this frame that took longer`. The card's times come
  back frames later and are put to the frame that they were taken in. Without
  them the line says `n/a`; it never shows those of another frame.
- `processor time`: how long the two threads that make a frame ran, against
  the time in which they had work, waits that we know of left out. `not
  running` is a wait that we don't know, or a thread that got no processor.
  Under Wine it is only known in steps of 10 to 16 ms, between two readings
  around the frame. Beside it: all other threads of the program, and page
  faults.

A picture that came after waiting for shaders, with the last one shown again
meanwhile, gets its line, but it does not count for the median nor for
`[PerfSlow]`, which says how many it left out.

`[PerfSlow]` compares with the mean of the middle half of the same 30 s. The
differences of a group add up to how much longer its pictures were;
`everything else` is what is left after the parts it lists.

Six kinds of work are timed on every thread (`perf::Timed`): shader compiles,
memory allocations and frees, mod loads, presents and new swapchains. When one
covers at least half of the part on the same thread, it is the cause. When the
part is a call into the driver or a wait for a lock, work on another thread is
named too: `present in the driver, with a mod being loaded on another thread`.
The share it covers is given, because running at the same time is evidence and
not proof.

Not known: what the game does by itself (only the processor time, page faults
and our own threads' work beside it), other programs, the driver's own
background work, and memory that the denoiser, the upscaler and the particles
allocate directly.

To time another kind of work, put one `perf::Timed step(perf::Cause::...)` at
the top of its scope.

### Naming a part of a frame

In code that runs on the host's or the render thread (`platform/perf_zones.h`):

    perf::Zone part("numbering materials"); // to the end of the scope
    part.next("copying every surface");     // ends the one before it
    perf::count("static surfaces copied by that", surfaces.size());

A zone inside another one is one of its parts. Names are literals. A
`gpu::GpuScope` is a zone too, under its pass's name or the one given last.
`perf::Stage` also tells the watchdog. On other threads a zone does nothing:
the work of a pool is wall time of the part that waits for it. Calls from
other threads of the game are not in the parts. They appear as the count
`microseconds in calls from the game's other threads`.

A name whose count begins with `bytes` is written in KB or MB.

### What it costs

Always on: zones, counts and the readings of the processor time. Measured on
a Ryzen 9 9950X3D outside a game: 15 to 17 ns a zone, below 1 ns a count, and
1.2 us for a frame with 72 zones and 8 counts, taken and handed over (1.6 us
for the slowest hundredth). A call into OpenRemix takes about 40 ns more, so
a thousand draws add .04 ms.

Behind a switch: the pass timers. They need the card to finish work at each
border, so they cost its time. The detailed level times half of the frames,
`rtx.native.gpuPassTimers = 1` all of them. With neither, `[PerfPasses]` and
the passes of a slow frame are `n/a`.

### How it is collected

The threads that render hand small events to a queue and never wait for it: no
locks, text or file access there. One thread turns them into lines
(`platform/perf_collector.cpp`) and writes them (`platform/perf_log.cpp`),
handing every line to the system at once; the watchdog is a second one. When
the queue is full, events are dropped and counted in the next line.

## timings.txt

An empty file `timings.request` in the profile directory (`REMIX_CONFIG_DIR`,
else `openremix` beside the game) is answered within 30 frames with
`timings.txt`: the averages, percentiles and slowest frames since the last
request.

| Lines | Needs |
| --- | --- |
| `GPU frame`, and one line per pass | `rtx.native.gpuPassTimers = 1` |
| Everything starting with `#`: pacing, `Present` and its waits, scene preparation, host calls, slow frames | nothing |
| `# card over N frames` | a queue with timestamps |
| `# card memory` | `VK_EXT_memory_budget` |

`had work` is the share of the wall time in which one of our frames was on the
card, from its first command to its last. It does not say that the card was
full, and a frame's wait for the screen's image is part of it. `idle before a
frame` is the time in which the card had nothing of ours to do.
