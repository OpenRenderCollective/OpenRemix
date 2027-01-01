#!/usr/bin/env python3
"""Generate NVIDIA Flow's shader headers (third_party/physx/PhysX/flow) for the Flow libraries.

Flow's compute shaders are HLSL, compiled to SPIR-V by its own tools (nvflowshadercompiler and
nvflowshadertool, linked against slang). Those tools emit headers holding the SPIR-V and the binding
layouts that Flow's C++ includes. Only the Vulkan variant is made, the one OpenRemix uses on every
target, so a Windows cross build includes the same headers as a native one. (On Windows the tools would
make a Direct3D 12 variant too, which needs dxc: vulkan_only.)

The tools are built for the build machine with the environment's C++ compiler against the pinned slang
release (toolchain.lock.json 'slang', the one NUMOS uses), and their output is cached, keyed by Flow's
sources, slang and this script, under the shader tool cache: a new build directory copies it instead of
compiling the shaders again (about a minute).

It also writes NvFlowTypes.h without dllexport (force-included by the Flow libraries) so a Windows
remix.dll does not export Flow's entry points: the version script hides them on Linux.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request

ROOT = Path(__file__).resolve().parents[2]
LOCK = json.loads(Path(__file__).with_name('toolchain.lock.json').read_text())
FLOW = ROOT / 'third_party/physx/PhysX/flow'
WINDOWS = sys.platform == 'win32'
PROJECTS = ['source/nvflow/NvFlow.nfproj', 'source/nvflowext/NvFlowExt.nfproj']
# Raise to regenerate every cached output after changing how it is made.
LAYOUT = 1


def sources_digest():
    """Everything the generated headers depend on: Flow's shaders, headers and tool sources."""
    digest = hashlib.sha256()
    for folder in ('include', 'shared', 'source/nvflow', 'source/nvflowext', 'source/nvflowshadercompiler',
                   'source/nvflowshadertool'):
        for path in sorted((FLOW / folder).rglob('*')):
            if path.is_file() and path.suffix in ('.h', '.hlsl', '.hlsli', '.cpp', '.nfproj'):
                digest.update(str(path.relative_to(FLOW)).encode())
                digest.update(path.read_bytes())
    return digest.hexdigest()


def host_name():
    """The build machine, as toolchain.lock.json and Flow's _build folders name it."""
    machine = {'amd64': 'x86_64', 'x86_64': 'x86_64', 'arm64': 'aarch64', 'aarch64': 'aarch64'}[platform.machine().lower()]
    if sys.platform not in ('linux', 'win32'):
        raise SystemExit('Flow shaders are generated on Linux and Windows build machines only: configure with -Dflow=disabled')
    return f'{"windows" if WINDOWS else "linux"}-{machine}'


def fetch_slang(work):
    """The pinned slang release: headers and libslang for the compiler, as toolchain.py fetches slangc."""
    host = host_name()
    entry = LOCK['slang'].get(host)
    if entry is None:
        raise SystemExit(f'No pinned slang release for {host}')
    archive = work / 'slang.tar.gz'
    with urllib.request.urlopen(entry['url']) as response:
        archive.write_bytes(response.read())
    if hashlib.sha256(archive.read_bytes()).hexdigest() != entry['sha256']:
        raise SystemExit('slang release archive checksum mismatch')
    with tarfile.open(archive) as tar:
        tar.extractall(work / 'slang', filter='data')
    return work / 'slang'


def compiler():
    for name in (os.environ.get('REMIX_FLOW_HOST_CXX', ''), 'clang++', 'c++', 'g++'):
        if name and shutil.which(name):
            return shutil.which(name)
    raise SystemExit('No C++ compiler for the build machine (set REMIX_FLOW_HOST_CXX)')


def vulkan_only(work):
    """The shader compiler's sources, without the Direct3D 12 pass it makes on Windows."""
    sources = sorted((FLOW / 'source/nvflowshadercompiler').glob('*.cpp'))
    if not WINDOWS:
        return [str(p) for p in sources]
    path = FLOW / 'source/nvflowshadercompiler/ShaderPreprocessor.cpp'
    text = path.read_text(encoding='utf-8')
    passes = 'NvFlowUint64 slangPasses = 2u;'
    if text.count(passes) != 1:
        raise SystemExit(f'{path} changed: its Direct3D 12 pass was not found')
    changed = work / path.name
    changed.write_text(text.replace(passes, 'NvFlowUint64 slangPasses = 1u;'), encoding='utf-8')
    return [str(changed if p == path else p) for p in sources]


def generate(work, generated):
    slang = fetch_slang(work)
    cxx = compiler()
    common = ['-O2', '-std=c++17', '-w', f'-I{FLOW}/shared', f'-I{FLOW}/include/nvflow', f'-I{FLOW}/include/nvflow/shaders']
    shared = sorted(str(p) for p in (FLOW / 'shared').glob('*.cpp'))
    # nvflowshadertool runs the compiler from ../../../_build/<host>/release, and the projects
    # name their include folders ../../../include and so on: both relative to a folder three levels
    # below Flow's root. A tree of links (copies on Windows, where links need a privilege) gives it
    # that layout without writing into the submodule.
    tree = work / 'tree'
    tool_dir = tree / '_build' / host_name() / 'release'
    tool_dir.mkdir(parents=True)
    for name in ('include', 'source', 'shared'):
        if WINDOWS:
            shutil.copytree(FLOW / name, tree / name)
        else:
            (tree / name).symlink_to(FLOW / name)
    suffix = '.exe' if WINDOWS else ''
    if WINDOWS: # no rpath: the libraries go beside the program
        for library in (slang / 'bin').glob('*.dll'):
            shutil.copy2(library, tool_dir)
    subprocess.run([cxx, *common, f'-I{slang}/include', f'-I{FLOW}/source/nvflowshadercompiler', *shared,
                    *vulkan_only(work), f'-L{slang}/lib', '-lslang',
                    *([] if WINDOWS else [f'-Wl,-rpath,{slang}/lib']),
                    '-o', str(tool_dir / f'nvflowshadercompiler{suffix}')], check=True)
    shadertool = work / f'nvflowshadertool{suffix}'
    subprocess.run([cxx, *common, *shared, *sorted(str(p) for p in (FLOW / 'source/nvflowshadertool').glob('*.cpp')),
                    '-o', str(shadertool)], check=True)
    cwd = tree / '_compiler' / 'gmake' / 'nvflow'
    cwd.mkdir(parents=True)
    for project in PROJECTS:
        result = subprocess.run([str(shadertool), generated.as_posix(), f'../../../{project}'], cwd=cwd,
                                capture_output=True, text=True)
        log = result.stdout + result.stderr
        if result.returncode != 0 or 'error' in log.lower():
            sys.stderr.write(log)
            raise SystemExit(f'Flow shader generation failed for {project}')
    # The compiler leaves its inputs (.hlsl, .tmp.hlsl) beside the headers: only headers are kept.
    for path in list(generated.rglob('*')):
        if path.is_file() and not path.name.endswith('.h'):
            path.unlink()


def api_header(output):
    """NvFlowTypes.h with NV_FLOW_API not exporting: Flow links into remix.dll statically."""
    text = (FLOW / 'include/nvflow/NvFlowTypes.h').read_text()
    text = text.replace('__declspec(dllexport)', '')
    # Its includes resolve from include/nvflow, not from the generated folder.
    shader_types = (FLOW / 'include/nvflow/shaders/NvFlowShaderTypes.h').as_posix()
    text = text.replace('#include "shaders/NvFlowShaderTypes.h"', f'#include "{shader_types}"')
    output.write_text(text)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True, help='Folder for the generated headers')
    parser.add_argument('--stamp', type=Path, required=True, help='Header written last (the build target)')
    parser.add_argument('--cache', default='', help='Cache (default: _work/tools/shader-toolchain)')
    args = parser.parse_args()
    cache = Path(args.cache).resolve() if args.cache else ROOT / '_work/tools/shader-toolchain'
    entry = LOCK['slang']
    key = hashlib.sha256(json.dumps([LAYOUT, entry, sources_digest(), Path(__file__).read_text()],
                                    sort_keys=True).encode()).hexdigest()[:16]
    final = cache / f'flow-{key}'
    if not (final / 'complete').exists():
        cache.mkdir(parents=True, exist_ok=True)
        scratch = Path(tempfile.mkdtemp(prefix='flow-', dir=cache))
        try:
            print(f'Generating Flow shaders in {final} (once per machine)', flush=True)
            (scratch / 'work').mkdir()
            generate(scratch / 'work', scratch / 'generated')
            shutil.rmtree(scratch / 'work')
            (scratch / 'complete').touch()
            try:
                scratch.rename(final)
            except OSError:
                if not (final / 'complete').exists():
                    raise
        finally:
            shutil.rmtree(scratch, ignore_errors=True)
    if args.output.exists():
        shutil.rmtree(args.output)
    shutil.copytree(final / 'generated', args.output)
    api_header(args.output / 'NvFlowTypes.h')
    args.stamp.write_text(f'// Flow shaders {key}\n')


if __name__ == '__main__':
    main()
