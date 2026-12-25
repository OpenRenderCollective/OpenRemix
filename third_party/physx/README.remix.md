# NVIDIA PhysX SDK and Flow

PhysX: https://github.com/NVIDIA-Omniverse/PhysX (tag and revision in `upstream.json`).
Copyright NVIDIA Corporation; BSD 3-Clause License (`PhysX/LICENSE.md`, and the SPDX headers of
the `physx/` and `flow/` sources).

Fire and smoke: NVIDIA Flow 2.2 (`PhysX/flow`). Water splashes: the PhysX SDK's PBD particles on
the GPU (`PhysX/physx`).

`PhysX` is a git submodule and is never modified. Check it out without recursion:

    git submodule update --init third_party/physx/PhysX

`meson.build` here builds Flow's simulation (`flow/source/nvflow`, `flow/source/nvflowext` with its
Vulkan and CPU backends) as one static library; Flow's editor, its prebuilt GLFW and its premake
build are not used. Flow's HLSL compute shaders are compiled to SPIR-V headers at build time by
`scripts/shaders/flow.py`, which builds Flow's own shader tools on the build machine against the
pinned slang release (`scripts/shaders/toolchain.lock.json`). `-Dflow=auto` builds without Flow
when the submodule is absent.

PhysX's CPU libraries are built static by `scripts/common/build-physx.py` with CMake, out of
tree (`PX_OUTPUT_*_DIR`), without the CUDA projects but with GPU support kept
(`scripts/common/physx-compile.sh` undefines `DISABLE_CUDA_PHYSX`; on clang-cl,
`scripts/common/physx-rc.sh` stands in for the resource compiler, whose UTF-16 `.rc` files only
carry version strings). `-Dphysx_root=` links them. PhysX's CUDA library, `PhysXGpu_64`, is built
from the same sources with nvcc (CUDA 12.8) by `scripts/linux/build-physx-gpu.sh` (a podman CUDA
image) and `.github/workflows/physx-gpu.yml` (Windows), and loaded at run time beside the runtime.

Packages carry `PhysX.md` (licence) and `PhysX-provenance.md` (this file).
