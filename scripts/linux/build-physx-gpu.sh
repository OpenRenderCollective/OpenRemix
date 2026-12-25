#!/bin/sh
# Builds PhysX's GPU library, libPhysXGpu_64.so, from the submodule (third_party/physx).
#   build-physx-gpu.sh [ROOT] [OUT] [JOBS]
# ROOT is the repository (default: this script's), OUT the build folder (default
# ROOT/_work/deps/native/physxgpu-build): the library and PhysX's licence land in OUT/dist.
# PhysX 5.9.1 wants CUDA 12.8, whose nvcc accepts host compilers up to GCC 14. Run where
# nvcc and the GL headers (CUDA's cudaGL.h) are: NVIDIA's nvidia/cuda:12.8.1-devel-ubuntu24.04
# with libgl-dev, as CI does. Without nvcc, the script runs itself in that image with podman.
set -eu
ROOT=$(cd "${1:-$(dirname "$0")/../..}" && pwd)
OUT=${2:-$ROOT/_work/deps/native/physxgpu-build}
JOBS=${3:-$(nproc)}
IMAGE=docker.io/nvidia/cuda:12.8.1-devel-ubuntu24.04

if ! command -v nvcc >/dev/null 2>&1 && [ ! -x /usr/local/cuda/bin/nvcc ]; then
  command -v podman >/dev/null || { echo "build-physx-gpu.sh: needs nvcc (CUDA 12.8) or podman" >&2; exit 1; }
  mkdir -p "$OUT"
  exec podman run --rm --security-opt=label=disable -v "$ROOT:/src" -v "$OUT:/build" "$IMAGE" \
    sh -c 'export DEBIAN_FRONTEND=noninteractive
           command -v cmake >/dev/null || { apt-get update -qq && apt-get install -y -qq cmake ninja-build libgl-dev >/dev/null; }
           sh /src/scripts/linux/build-physx-gpu.sh /src /build '"$JOBS"
fi
export PATH="$PATH:/usr/local/cuda/bin"

# The CPU libraries of this configure are not built: only the PhysXGpu target, for Turing
# and newer (PhysX's reduced architectures: sm_75..120, PTX for later GPUs).
# PhysX writes its outputs under its own tree unless told otherwise.
cmake -S "$ROOT/third_party/physx/PhysX/physx" -B "$OUT/b" -G Ninja -DCMAKE_BUILD_TYPE=release \
  -DPX_GENERATE_GPU_PROJECTS=ON -DPX_GENERATE_GPU_REDUCED_ARCHITECTURES=ON \
  -DPX_GENERATE_STATIC_LIBRARIES=ON -DPX_GENERATE_GPU_STATIC_LIBRARIES=OFF \
  -DPX_BUILDSNIPPETS=OFF -DPX_BUILDPVDRUNTIME=OFF \
  -DPX_OUTPUT_LIB_DIR="$OUT/out" -DPX_OUTPUT_BIN_DIR="$OUT/out" -DPX_OUTPUT_DLL_DIR="$OUT/out" \
  -DCMAKE_CXX_FLAGS=-Wno-error
cmake --build "$OUT/b" --parallel "$JOBS" --target PhysXGpu
mkdir -p "$OUT/dist"
find "$OUT/out" -name 'libPhysXGpu_64.so' -exec cp {} "$OUT/dist/" \;
cp "$ROOT/third_party/physx/PhysX/LICENSE.md" "$OUT/dist/PhysX.md"
test -f "$OUT/dist/libPhysXGpu_64.so"
