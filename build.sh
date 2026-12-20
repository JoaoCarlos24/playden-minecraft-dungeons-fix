#!/bin/sh
# Builds libcef.dll with MinGW-w64 (no C runtime needed; a few helpers come from ntdll).
set -e
cd "$(dirname "$0")"
mkdir -p build
x86_64-w64-mingw32-dlltool -d src/ntdll_min.def -l build/libntdll_min.a
x86_64-w64-mingw32-gcc -Os -Wall -Wextra -Wno-cast-function-type -shared -nostdlib -fno-builtin \
  -e DllMain -s -o libcef.dll src/shim.c src/libcef.def build/libntdll_min.a \
  -lkernel32 -luser32 -lws2_32 -lgcc
sha256sum libcef.dll
