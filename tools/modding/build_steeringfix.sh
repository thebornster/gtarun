#!/bin/sh
# Builds SteeringFix.asi (32-bit Windows DLL, no CRT) into the given directory, default game/sa_plus/scripts.
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-$here/../../game/sa_plus/scripts}
llvm=/opt/homebrew/opt/llvm/bin
tmp=$(mktemp -d)
printf 'LIBRARY kernel32.dll\nEXPORTS\nVirtualProtect@16\nGetModuleFileNameA@12\nGetPrivateProfileIntA@16\n' > "$tmp/kernel32.def"
"$llvm/llvm-dlltool" -m i386 -k -d "$tmp/kernel32.def" -l "$tmp/kernel32.lib"
"$llvm/clang" --target=i686-pc-windows-msvc -O2 -msse2 -mfpmath=sse -fno-builtin -ffreestanding \
    -c "$here/steeringfix.c" -o "$tmp/steeringfix.o"
lld-link /dll /nodefaultlib /entry:DllMain@12 /subsystem:windows /machine:x86 \
    "$tmp/steeringfix.o" "$tmp/kernel32.lib" /out:"$out/SteeringFix.asi"
rm -rf "$tmp"
