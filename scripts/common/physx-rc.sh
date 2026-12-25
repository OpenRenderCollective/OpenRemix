#!/bin/sh
# Resource compiler for the PhysX SDK's Windows build (CMAKE_RC_COMPILER). PhysX's .rc files
# hold only version information, in UTF-16 and with MFC's winres.h, which neither llvm-rc
# nor xwin's SDK provide. They only ever reach static libraries linked into remix.dll, where
# they are of no use, so each becomes an empty resource file: the 32-byte null header.
for arg; do
  case "$arg" in
    /fo?*|-fo?*) out=${arg#??} ;;
    /fo|-fo) next=1; continue ;;
  esac
  [ -n "$next" ] && { out=$arg; next=; }
done
[ -n "$out" ] || { echo "physx-rc.sh: no /fo output" >&2; exit 1; }
printf '\0\0\0\0\040\0\0\0\377\377\0\0\377\377\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0' > "$out"
