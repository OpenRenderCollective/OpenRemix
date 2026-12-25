# NVIDIA Flow

PhysX repository: https://github.com/NVIDIA-Omniverse/PhysX (tag and revision in `upstream.json`).
Copyright NVIDIA Corporation; BSD 3-Clause License (`PhysX/LICENSE.md`, and the SPDX headers of
the `flow/` sources).

Fire and smoke: NVIDIA Flow 2.2 (`PhysX/flow`). The PhysX SDK itself (`PhysX/physx`) is not
built or used.

`PhysX` is a git submodule and is never modified. Check it out without recursion:

    git submodule update --init third_party/physx/PhysX

`meson.build` here builds Flow's simulation (`flow/source/nvflow`, `flow/source/nvflowext` with its
Vulkan and CPU backends) as one static library; Flow's editor, its prebuilt GLFW and its premake
build are not used. Flow's HLSL compute shaders are compiled to SPIR-V headers at build time by
`scripts/shaders/flow.py`, which builds Flow's own shader tools on the build machine against the
pinned slang release (`scripts/shaders/toolchain.lock.json`). `-Dflow=auto` builds without Flow
when the submodule is absent.

Packages carry `PhysX.md` (licence) and `PhysX-provenance.md` (this file).
