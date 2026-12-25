#!/bin/sh
# Compiler launcher for the PhysX SDK's CPU libraries (CMAKE_<LANG>_COMPILER_LAUNCHER).
# PhysX's CMake defines DISABLE_CUDA_PHYSX whenever its CUDA projects are not built, which
# compiles out the loading of PhysXGpu; OpenRemix builds PhysXGpu separately (CUDA), so the
# define is undone here. Its -Werror is relaxed too: newer compilers than PhysX's pins warn.
# The flags go after PhysX's own, so they win, but before clang-cl's "--" (its sources).
compiler=$1; shift
case "$compiler" in
  *clang-cl*|*cl.exe) extra="-Wno-error /UDISABLE_CUDA_PHYSX" ;;
  *) extra="-Wno-error -UDISABLE_CUDA_PHYSX" ;;
esac
placed=
for arg; do
  shift
  if [ -z "$placed" ] && [ "$arg" = "--" ]; then
    for flag in $extra; do set -- "$@" "$flag"; done
    placed=1
  fi
  set -- "$@" "$arg"
done
[ -n "$placed" ] || for flag in $extra; do set -- "$@" "$flag"; done
exec "$compiler" "$@"
