#!/usr/bin/env python3
"""Build the PhysX SDK's CPU libraries (static, release) from the submodule.

    build-physx.py --output PREFIX [--toolchain clang-cl-xwin.cmake] [--jobs N]

PhysX (third_party/physx/PhysX/physx) is configured through its own CMake entry with its CUDA
projects off: PhysXGpu, the CUDA part, is built apart (scripts/linux/build-physx-gpu.sh and CI)
and loaded at run time. The libraries keep their GPU support, though: physx-compile.sh undoes
the DISABLE_CUDA_PHYSX that PhysX defines without its CUDA projects, and relaxes its -Werror
for compilers newer than its own. A clang-cl cross build (--toolchain, xwin's) compiles
PhysX's UTF-16 version resources to empty ones (physx-rc.sh). The submodule is not written:
outputs go under PREFIX's build folder, installs to PREFIX (include/, lib/). Build once; delete
PREFIX to rebuild. Pass the prefix to Meson as -Dphysx_root.
"""
import argparse
import subprocess
from pathlib import Path


def main():
    root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--toolchain', type=Path, help='CMake toolchain file (a clang-cl cross build)')
    parser.add_argument('--cmake', default='cmake')
    parser.add_argument('--jobs', type=int, default=8)
    args = parser.parse_args()
    prefix = args.output.resolve()
    if (prefix / 'include/PxPhysicsAPI.h').exists() and (prefix / 'lib').is_dir():
        return
    source = root / 'third_party/physx/PhysX/physx'
    if not (source / 'CMakeLists.txt').exists():
        raise SystemExit('The PhysX submodule is missing: git submodule update --init third_party/physx/PhysX')
    build = prefix.parent / (prefix.name + '-build')
    launcher = root / 'scripts/common/physx-compile.sh'
    options = ['-DCMAKE_BUILD_TYPE=release', '-DCMAKE_INSTALL_PREFIX=' + str(prefix),
               '-DPX_GENERATE_GPU_PROJECTS=OFF', '-DPX_GENERATE_STATIC_LIBRARIES=ON',
               '-DPX_BUILDSNIPPETS=OFF', '-DPX_BUILDPVDRUNTIME=OFF',
               '-DCMAKE_C_COMPILER_LAUNCHER=' + str(launcher), '-DCMAKE_CXX_COMPILER_LAUNCHER=' + str(launcher)]
    options += ['-DPX_OUTPUT_' + kind + '_DIR=' + str(build / 'out') for kind in ('LIB', 'BIN', 'DLL')]
    if args.toolchain:
        # The DLL CRT (/MD), as remix.dll's; the version resources as empty ones.
        rules = build / 'physx-rc-rules.cmake'
        build.mkdir(parents=True, exist_ok=True)
        rules.write_text('set(CMAKE_RC_COMPILE_OBJECT "%s /fo <OBJECT> <SOURCE>")\n' %
                         (root / 'scripts/common/physx-rc.sh'))
        options += ['-DCMAKE_TOOLCHAIN_FILE=' + str(args.toolchain.resolve()),
                    '-DCMAKE_USER_MAKE_RULES_OVERRIDE=' + str(rules),
                    '-DNV_USE_STATIC_WINCRT=OFF', '-DNV_USE_DEBUG_WINCRT=OFF']
    else:
        options += ['-DCMAKE_C_COMPILER=clang', '-DCMAKE_CXX_COMPILER=clang++']
    subprocess.run([args.cmake, '-S', str(source), '-B', str(build), '-G', 'Ninja', *options], check=True)
    subprocess.run([args.cmake, '--build', str(build), '--parallel', str(args.jobs)], check=True)
    subprocess.run([args.cmake, '--install', str(build)], check=True)


if __name__ == '__main__':
    main()
