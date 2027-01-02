# Performance log

What a frame costs, on the processor and on the card, what holds the frame rate
back, and why some frames take longer. For any host, and for reports from
players as well as for measuring.

## Switching it on

| Setting | Values | Default |
| --- | --- | --- |
| `rtx.native.performanceLog` | `off`, `summary`, `passes`, `detail` | `off` |

Each level has all of the one before it:

- `summary`: a report every 30 s, the longest slow frames, and what hangs.
  For playing, and for a player's report.
- `passes`: a report every 5 s, the time of each pass on the card, the time
  between them, the host's calls by name. For measuring. Half of the frames
  carry timestamps.
- `detail`: every slow frame has its rows, not only the longest.

It can be changed at any time: in the profile, in the settings window
(Diagnostics, **Performance log**), or by the host with
`remixapi_SetConfigVariable("rtx.native.performanceLog", "passes")`.

The file is `performance.log` in the profile directory (`REMIX_CONFIG_DIR`,
else `openremix` beside the program). Switched on again in the same run, it
goes on in the same file. The run before is kept as
`performance.previous.log`. At 16 MiB the file is put aside as
`performance.earlier.log`, in the place of the one before, and a new one begins
with the same head, so the log never takes more than 32 MiB for a run. It holds
no paths, user names or window titles; settings that could contain a path are
only named. What the host names is its own.

## Reading it

Python 3.9 and nothing else is needed:

    python scripts/common/performance_log.py explain performance.log
    python scripts/common/performance_log.py summary performance.log
    python scripts/common/performance_log.py compare before.log after.log
    python scripts/common/performance_log.py html performance.log

- `explain` says in plain words what the limit is, what most of the time goes
  to, and what slow frames cost.
- `summary` has the figures: frame rate, the slowest 1 and 5 %, the limit, the
  largest passes, both threads by part, slow frames by cause, memory, scene.
- `compare` sets two runs side by side. It refuses when card, resolution,
  renderer, upscaler, V-Sync, generated pictures or (by more than a quarter)
  the scene's size differ, unless `--anyway` is given, and warns of every other
  setting that differs. Each row says whether the difference is more than the
  noise: the runs are cut into stretches of 5 s, and their spread gives the
  border (Student's t, 95 %; one and a half times that for the long lists, of
  which some would be over it by chance). That is the noise inside a run. How
  far two runs differ by themselves only a second run of the same build tells.
- `html` writes one page with the frame times as a picture; it loads nothing.

`--skip 30` leaves out the reports of the first 30 s, where shaders compile.
`--section "town"` takes only what the host marked so.

## The format

Lines of UTF-8 text:

    [14:03:22.118] [Limit] by="the card" cardHadWorkPercent=97.3 cardIdleMs=0.31

the local time, a tag, and values. The unit is the end of the key (`Ms`, `MiB`,
`Percent`). A text with anything but letters, digits and `._-/` is in quotes,
with `\` before `"` and `\`. `n/a` was not measured or does not apply; it is
never written as 0. Lines with `#` are comments. `[Stop]` and `[GpuStall]` are
sentences, because they are written when little else works. `[Log] format=1`
comes first: the number goes up when a row changes its meaning. New rows and
keys may come without that, so a reader skips what it does not know.

Where things happen:

| Row | What |
| --- | --- |
| `[Log]` | Format, version, date, level; `part` when it follows a full file |
| `[Device]`, `[System]` | Card, vendor, driver, what can be measured on it, frames in flight; system, processor threads, memory |
| `[Setting]` | At the start each setting that is not at its default, then every change with the value before. A change ends the running report, so no report mixes two settings |
| `[NotInEffect]` | What is asked for and not in effect, with the reason |
| `[Picture]` | Renderer, rendered and shown size, upscaler and quality, generated pictures, V-Sync, low latency: on change, and in each report |
| `[Mark]` | The host's text. With `section=begins` a report of its own begins |
| `[Slow]` and `[SlowPart]`, `[SlowCount]`, `[SlowPass]`, `[SlowThread]`, `[SlowMeanwhile]`, `[SlowBeside]` | A slow frame, its cause, and everything known about it |
| `[MemoryGrowth]` | The card's memory in use grew by 128 MiB, at most every 5 s, and what OpenRemix itself allocated meanwhile. Growth without that is the driver's, a library's, or that of a device the host has beside ours |
| `[NoPicture]` | A whole report's time without a picture |
| `[GpuStall]`, `[Stop]` | The card or a thread hangs, below |
| `[Now]` | The last line, every 2 s: the running report in short. Written over by the next, so a program that ends without a word leaves its last seconds |
| `[End]`, `[EndCause]` | The whole run, when the log is switched off or the program ends. Its percentiles are within 1 % |

A report is the stretch since the one before. The whole comes first, then its
parts, which add up to it with the rest:

| Row | What |
| --- | --- |
| `[Report]` | Number, level, length, its frames, the section; `eventsLost` when the queue was full |
| `[Frames]` | Pictures rendered and shown, frame times, slow frames and the time lost in them |
| `[Limit]` | What holds the frame rate back |
| `[Card]` | The card's time with work, and idle, over the frames |
| `[Thread]` | For the two threads that make a frame: work, waits that we know of, nothing to do; `ranMs` is the processor time. For all others: the processor time together, and page faults |
| `[Part]` | The parts of a thread's frame and the parts inside them, down to 2 % of the frame; `selfMs` is what a part's own parts leave |
| `[Count]` | How much there was to do in a frame |
| `[Beside]` | Shader compiles, memory allocations and frees, mod loads, new swapchains, the host's work on other threads |
| `[Cause]` | The slow frames by cause, all of them |
| `[Group]`, `[GroupPart]`, `[GroupCount]` | The slow frames, the slowest 5 % and 1 % against the usual frame (the mean of the middle half): which parts took how much longer, and what there was more of |
| `[Passes]`, `[Pass]`, `[Gap]` | From `passes` on: the card's time by pass, and the time between passes by place |
| `[Call]` | From `passes` on: the host's calls into OpenRemix by name, summed over its threads, with the longest one |
| `[Scene]` | The work: instances or draws, lights, bounces, pixels lit, light cache |
| `[Memory]` | The card's memory used and allowed, its highest, and the program's main memory |
| `[Times]` | Every frame time of the report |

## What the figures mean

- **Frame time** is the wall time between two rendered pictures leaving the
  driver's present call. When the screen took them is not measured. Generated
  pictures, pictures shown twice and pictures repeated while shaders compile
  are counted beside it, not in it. Every frame counts in every figure.
- **Slow** is a frame that took more than 1.4 times the usual one before it (the
  median of the last 128) and at least 1 ms more. That is one missed refresh at
  any frame rate. The time lost is what it took beyond the usual.
- **The card had work** is wall time from a frame's first command to its last.
  It does not say that the card was full, and it contains a wait for the
  screen's image, which matters with V-Sync.
- **The limit** is the card when it had work at least 90 % of the time; with
  V-Sync on, the row says that it may only wait for the screen. Otherwise it is
  the longest of the processor's side: the host's own work, its calls into
  OpenRemix, the render thread, presenting, or the low latency wait. A host
  whose thread ran for less than half of its time waits by itself: for a frame
  limit, or for another thread of its own. The rule is in `platform/perf_limit.h`.
- **Work and processor time**: work is the time in no wait that we know of.
  Work that did not run (`notRunningMs`) is a wait that we don't know, or a
  thread that got no processor.
- **The pixels lit** are the share the lighting pass is run for. Two frame rates
  compare only with the same work beside them.

On a card or queue without timestamps the card's figures are `n/a` and the
limit is judged from the waits. Nothing else depends on them.

## The card's passes

A pass's time runs from the end of the work before it to its own end, on the
card's one queue, without the passes inside it. From the level `passes` on, half
of the frames are timed, in no fixed rhythm. The difference between the two halves is
given as the timers' own cost (`timersCostMs`); with `rtx.native.gpuPassTimers = 1` every frame
is timed and the cost is `n/a`. Passes of one name in a frame are added, and a
frame without a pass counts as 0 for it.

No time is left out: what lies outside every pass is `between the
passes`, and what lies in the path tracer between its passes is `Path tracer:
barriers, copies, other`. `[Gap]` lists both by place. Recorded there, without a timer of their own:

| Between | Work |
| --- | --- |
| the start and the first trace | frame constants, layout changes of the images kept from the last frame |
| the light cache's passes | clearing its counters, copying them for the processor |
| the wavefront passes | clearing the queue counters, one small dispatch per bounce that writes the next dispatch sizes, a barrier after each kernel |
| the traces and the denoiser | clears of results that no pass writes in this frame, the exposure's copy for the processor |

A barrier has no time of its own: the wait for the pass before it to end and
for the caches to be written counts to the gap.

`rtx.native.gpuPassTimerParts = 1` (default 0; with `rtx.native.gpuPassTimers`
or the level `passes`) puts timestamps around them too: each barrier, fill,
copy and argument dispatch between two passes becomes a row, named by its kind
and the part of the frame it is in; rows of one name are added. What is still
left stays in the two rows above, and `[Gap]` says where. A barrier inside a pass stays that pass's. A row
holds the wait until the work before the barrier is done with its caches; that
the next pass starts on an empty card is in that pass's time. The parts add up
to 160 pairs of timestamps a frame, which cost time themselves: compare
whole-frame times with the setting off.

## Slow frames

The wall time between the two pictures is laid out in parts: what the host's
thread did until the frame began to render (its own work, its calls into
OpenRemix, `Present`, mods, the low latency wait), then the render thread's
steps (scene preparation, waiting for the card, for a screen image or for the
queue, recording, submitting, present). `[SlowPart]` has each with its usual
time, and the parts inside them. What no part covers is `not accounted for`;
when that is the largest, the cause is `unknown`.

`cause` is the part that took the most beyond its usual time, followed inwards
to the part that has most of it. Seven kinds of work are timed on every thread
(`perf::Timed`). When one covers at least half of that part on the same thread,
it is the cause. When the part is a call into the driver or a wait for a lock,
work on another thread is named too: `present in the driver, with a mod being
loaded on another thread`. `evidence` gives the share, because running at the
same time is evidence and not proof.

- `[SlowCount]`: how much there was to do, with the usual value.
- `[SlowPass]`: the card's passes that took longer in this very frame. The
  card's times come back frames later and are put to the frame they were taken
  in; `passesTimed=no` when this one carried no timers.
- `[SlowThread]`: how long the threads ran against the time they had work.
  `exact=no`: known only between two readings around the frame, `inMs` apart,
  which Wine gives in steps of 10 to 16 ms.
- `[SlowMeanwhile]`: what the render thread did while the host was busy.
- `[SlowBeside]`: the timed work of all threads that ran during the frame.

Below `detail`, five slow frames of a report have their rows, and always one
that is longer than those. `[Cause]` counts all. A picture that came after
waiting for shaders counts as slow, but not for the usual time nor in `[Group]`.

Not known: what the host does by itself unless it says so, other programs, the
driver's own background work, and memory that the denoiser, the upscaler and
the particles allocate directly.

## When the card hangs

With `VK_AMD_buffer_marker` (`passMarkers` in `[Device]`) the levels from
`passes` on let the card write the number of each pass it starts and
finishes into memory that stays readable after the device is lost.
`[GpuStall]` names both, and is on the disk before the program goes on. The
card reads ahead, so the pass that hangs is one of those between the last
finished and the last started. Without the extension only frames with pass
timers can tell, and some drivers return nothing after a loss.

A frame that is "not begun" waits for something. If its screen image is "not
there yet", it waits for the display (the compositor holds the image). If the
image is there, the card does other work first, of this program or another.

## When no picture comes

Only while the log is on, at any level. Switched off, OpenRemix writes nothing
about a hang here. What is left then: the system log's line `OpenRemix GPU
stall` when the card does not finish a frame within a second or the device is
lost, without the passes and without the wait for the screen's image.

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

On Windows and Wine the calls on each thread's stack follow, one thread every
quarter of a second: `calls of thread 1048: ntdll.dll+0x... < winevulkan.dll+0x...
< remix.dll+0x...`, the innermost first. First the listed threads that are not in
a wait we know of, then all others of the program: the host's, the driver's, a
library's. An offset goes to `llvm-symbolizer` with the library's symbols. The
addresses are every one on the stack that follows a call, so an older call can
stand between them. If the report breaks off, looking at the next thread hung.
A start that never gets to its first `Present` is written down in the same way.

A host that calls nothing (paused, minimised, loading) gets one line that says
so. That is no fault.

The watchdog has a thread of its own, because the log's writer needs the heap
for its lines. It takes none of the locks it reports on, asks for no memory and
calls neither Vulkan nor the C library's time functions, so it still writes
when the heap itself is what hangs. What it reads is `platform/watch.h`: a new
thread says `watch::Enter here("...")` at the top of its function, a stretch of
work `watch::step("...")`, and `watch::Wait wait("...")` goes around whatever
can block. A thread that is not listed there is only known by its number.

A remainder that is always on would be possible: the steps, waits and lock
holders, one watchdog thread that wakes four times a second, and its 16 KB of
text and 64 KB for stacks. From the costs below, that is two to five
nanoseconds at each of the few dozen places of a frame that say so, far below a
thousandth of a frame. It is not built: a player who meets a hang can switch
the log to `summary`, which has all of it.

## A host's own parts

The log knows what is inside OpenRemix, and of the host only how long it took.
The rest the host can say, from any thread and without cost while the log is
off (`remix_native_ext.h`):

    remixapi_BeginPerformancePartEXT("objects and animation");
    ...                                             // parts may nest
    remixapi_EndPerformancePartEXT();
    remixapi_AddPerformanceCountEXT("objects moved", moved);
    remixapi_MarkPerformanceEXT("town", REMIXAPI_PERFORMANCE_MARK_SECTION_EXT);

- On the thread that calls `Present` a part belongs to the frame: it appears in
  `[Part]` under `the host itself`, and a slow frame can name it as its cause.
  Calls into OpenRemix made within it are taken out and stay with the calls.
- On any other thread (loading, a worker) the outermost part is work beside the
  frames, in `[Beside]` and `[SlowBeside]`.
- Counts of all threads go to the frame that ends next.
- A section ends the report before it. Use one for each level, menu or part of
  a benchmark; a mark without the flag only leaves a line.
- `remixapi_GetPerformanceLogLevelEXT` tells whether it is worth gathering more.

Names are copied, cut off after 63 bytes, and should be few and fixed.

## Naming a part inside OpenRemix

In code that runs on the host's or the render thread (`platform/perf_zones.h`):

    perf::Zone part("numbering materials"); // to the end of the scope
    part.next("copying every surface");     // ends the one before it
    perf::count("static surfaces copied by that", surfaces.size());

A zone inside another one is one of its parts. Names are literals. A
`gpu::GpuScope` is a zone too, under its pass's name or the one given last.
`perf::Stage` also tells the watchdog. On other threads a zone does nothing:
the work of a pool is wall time of the part that waits for it. Calls from other
threads of the host appear as the count `microseconds in calls from the host's
other threads`. Work that can hold up a frame from anywhere gets one
`perf::Timed step(perf::Cause::...)` at the top of its scope.

## What it costs

Off: one look at a flag at each of these places, below 2 ns each (measured
outside a game on one desktop processor). No thread, no file, no allocation, no
timestamps beyond the two a frame that the latency figures take anyway.

`summary`: 14 ns a zone, below 1 ns a count, 1.1 us for a frame with 72 zones
and 8 counts, taken and handed over (same processor). One thread that wakes ten
times a second and one that wakes four times. On the card nothing.

`passes` and `detail`: the timestamps besides, two for each pass in half of the
frames. They need the card to finish work at each border, so they cost its
time; the log gives it as `timersCostMs`. With buffer markers, two small writes
a pass in every frame.

The threads that render hand small events to a queue and never wait for it: no
locks, text or file access there. One thread turns them into rows
(`platform/perf_collector.cpp`) and writes them (`platform/perf_log.cpp`),
handing every line to the system at once; the watchdog is a second one. When
the queue is full, events are dropped and counted.

## timings.txt

An empty file `timings.request` in the profile directory (`REMIX_CONFIG_DIR`,
else `openremix` beside the program) is answered within 30 frames with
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
