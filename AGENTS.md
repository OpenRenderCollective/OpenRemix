# Remix native runtime

This repository is an SDL3/Vulkan renderer with the retained Remix 0.1003 API.
Path tracing is the configured default, with raster fallback on unsupported hardware.
The opt-in Forward+ backend provides baked surface/probe lighting and optional ray-query effects.
Gameplay effects and UI remain rasterized. Compatibility exports remain supported;
the original RTX renderer and Direct3D injection runtime have been removed.

Use Clang, Meson and Ninja; on Windows use clang-cl in a Visual Studio developer environment.
First-party code is grouped under `src/native/{api,runtime,scene,raster,forward,pathtrace,platform,ui}`.
Tests mirror feature folders under `tests`. See [Forward+ architecture](docs/architecture/forward-lighting.md) for ownership.
CPU-only `scene` code must not depend on Vulkan, SDL, or either GPU backend. Backend GPU state
is private to each feature. Preserve existing API locking, resource lifetimes, callback re-entry,
and GPU synchronization when splitting or modifying methods.

Keep `public/include/remix` layouts, calling conventions and exports compatible.
Keep vendor sources/pins in `third_party` and the vendored `include/vulkan` tree unchanged unless
updating that dependency explicitly. NUMOS (sky) is the git submodule `third_party/numos/numos-sky`,
pinned in `third_party/numos/upstream.json`; check it out without `--recursive`
(`git submodule update --init third_party/numos/numos-sky`). `-Dsky=auto` builds without it.
NVIDIA PhysX 5.9.1 / Flow 2.2 (explosions and splashes, `docs/features/physics.md`) is the submodule
`third_party/physx/PhysX`, pinned in `third_party/physx/upstream.json`; check it out without
`--recursive` (`git submodule update --init third_party/physx/PhysX`). `-Dflow=auto` builds without it.
Splashes need `-Dphysx_root=` (`scripts/common/build-physx.py`) and `PhysXGpu_64` beside the
runtime (`scripts/linux/build-physx-gpu.sh`; Windows from the `physx-gpu` CI workflow).
Flow's HLSL is compiled on the host by `scripts/shaders/flow.py` (pinned slang, cached under
`_work/tools/shader-toolchain`), so the Windows cross build reuses the Linux-generated headers.
FSR on Windows loads AMD's signed ffx-api DLLs from the FidelityFX SDK 2.4.0 submodule
`third_party/fidelityfx/FidelityFX-SDK`, pinned in `third_party/fidelityfx/upstream.json` and
required by Windows builds (`git submodule update --init third_party/fidelityfx/FidelityFX-SDK`);
Linux links FSR 3.1.4 from `third_party/fsr31` (`upscale/fsr.h`).
TinyBVH (`third_party/tinybvh`, pinned in its `upstream.json`) builds the path tracer's acceleration
structures on devices without ray queries (`docs/features/software-ray-query.md`); `-Dforward=false` and
`-Dpathtrace_hardware_shaders=false` leave Forward+ and the ray-query shader stages out of a build.
`-Dpathtrace_uncached_shaders=false` stubs the lighting stages only devices without SHARC run (about
40% of the path tracer's shader optimization): developer builds only.
XeSS Super Resolution is Windows only, like FSR 4: it loads Intel's signed `libxess.dll` from the
XeSS SDK 3.0.2 submodule `third_party/xess/xess`, pinned in `third_party/xess/upstream.json` and
required by Windows builds (`git submodule update --init third_party/xess/xess`; `upscale/xess.h`).
OpenXR stereo output (`docs/features/openxr.md`) builds against the headers of the OpenXR SDK 1.1.65
submodule `third_party/openxr/OpenXR-SDK`, pinned in `third_party/openxr/upstream.json` and required by
Vulkan builds (`git submodule update --init third_party/openxr/OpenXR-SDK`); the loader is loaded at runtime.
Use two-space indentation and attached braces;
`.clang-format` covers maintained first-party C/C++ only (`.clang-format-ignore` lists the
vendored, generated and recorded sources it skips). Format with
`meson compile -C _work/build/native clang-format`; `clang-format-check` reports unformatted files.

Build: `CC=clang CXX=clang++ meson setup _work/build/native && meson compile -C _work/build/native`.
Test: `meson test -C _work/build/native --print-errorlogs`.
GPU tests require `-Dgpu_tests=true`, an SDL video driver and Vulkan device.
Enable `REMIX_VULKAN_VALIDATION=1 VK_LAYER_VALIDATE_SYNC=1` with the validation layer installed.
Shared build/package tools are in `scripts/common`; platform entry points are in `scripts/<platform>`.
Keep local outputs under `_work/{build,deps,packages,reports}`. Meson manages its SDL fallback
source/cache under `subprojects`; `SDL3.wrap` is tracked.

Readable shaders live in each renderer's `shaders` folder. The build generates their SPIR-V
(and the Metal libraries) into the build directory with `scripts/shaders/generate.py`; never commit
generated `embedded.h`, `embedded.bin` or `embedded_data.cpp`. The tools are glslang and
SPIRV-Tools (and for Metal upstream SPIRV-Cross with `scripts/shaders/patches`) at the revisions in
`toolchain.lock.json`, which `scripts/shaders/toolchain.py` builds once per machine into `_work/tools/shader-toolchain`
(`-Dshader_tools=` moves the cache). With NUMOS, it also fetches the pinned slangc release;
`scripts/shaders/sky.py` compiles the NUMOS passes and `src/native/sky/shaders/*.comp.slang` and
checks them against NUMOS's pass table and struct layouts (not its SPIR-V hashes, which come from
a Remix-only slangc build). Only NRD's DXC SPIR-V (`denoise/shaders/nrd_embedded.h`),
FSR 3.1's (`upscale/shaders/fsr31.h`) and the blue-noise tables stay committed; check them with
`generate.py nrd --check` / `fsr31 --check`.
Path-tracing SPIR-V is optimized with `spirv-opt -O` (inlined modules compile about twice as
fast on NVIDIA) and stored as XZ streams in `pathtrace/shaders/embedded.bin`; `embedded.h`
indexes them, `embedded_data.cpp` embeds the blob and `trace::shader()` decompresses a stage on
first use (vendored XZ Embedded).
`spirv-opt` is most of the build's time (minutes and several GB for the largest stages), so
`scripts/shaders/stage_cache.py` keeps each finished stage in `_work/shader-cache`, keyed by its
unoptimized SPIR-V and the tools: a stage whose SPIR-V did not change is not optimized again
(`REMIX_SHADER_CACHE=` with no value turns the cache off). Stages run longest first
(`-Dshader_jobs=` caps them; 0, the default, is one per CPU), their processes as many at once as
memory holds. With the pinned SPIRV-Tools, the path tracer's `-O` runs as its own pass list in
segments, one process each (`generate.py` `O_SEGMENTS`): the same output, but a stage holds its
10 GB peak only for the pass that needs it, so many more stages run at once. The NUMOS sky
is cached whole by its inputs. For iterating on shaders, `-Dshader_optimize=false` skips
`spirv-opt` (the path tracer's shaders in seconds instead of about ten minutes; the driver then
compiles them about twice as slowly): never for a release.
Standalone driver probes in `tools/vulkan-probes` require `-Dvulkan_probes=true` and shader tools.
macOS builds the native Metal backend in `src/native/metal` instead of the Vulkan runtime
(see `docs/features/metal-backend.md`). The build generates its libraries from the
same shaders (`scripts/shaders/generate.py metal`).
The developer panel's tabs (`src/native/ui`) are shared by both backends: they read backend state
only through the `ui/status.h` queries, answered by `runtime/ui_status.cpp` and `metal/ui.mm`.

Preserve `ref/`, Git history, linked worktrees, and archived evidence. Do not discard ignored
artifacts without an explicit cleanup scope from the user. Track architecture and feature docs only;
`.gitignore` allows the existing guides plus `docs/architecture/` and `docs/features/`.
Add new standalone architecture/feature guides to that allowlist. Required license notices stay tracked.
Write testing, verification, benchmark, and deployment reports under `_work/reports/`, not tracked docs.
Keep local benchmark output lean. Reuse the working build, bake cache, and package. Keep compact timing
summaries and the captures needed to support them. Clean up disposable captures and temporary binaries
from your own run once verified, and check available space before long runs.
Legacy reports in `docs/` remain local and ignored. Do not force-add reports or link tracked guides
to local testing evidence. Historical report paths describe the recorded revisions.
