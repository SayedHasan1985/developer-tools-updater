#!/bin/sh
# Builds dist/DevToolsUpdater.exe with MinGW-w64 (Linux, WSL or MSYS2).
# OUT and CFLAGS are for tests/run.sh.
set -eu
cd "$(dirname "$0")"
P=${CROSS-x86_64-w64-mingw32-}
OUT=${OUT-dist/DevToolsUpdater.exe}
mkdir -p build "$(dirname "$OUT")"
"${P}windres" -I src src/app.rc -O coff -o build/app.res
"${P}gcc" -std=c11 -Os -Wall -Wextra -municode -mwindows -static -s ${CFLAGS-} \
  -ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables \
  -Wl,--gc-sections,--dynamicbase,--nxcompat,--high-entropy-va,--no-insert-timestamp \
  -o "$OUT" src/main.c build/app.res \
  -lshell32 -lole32 -luuid -luser32 -ladvapi32
ls -l "$OUT"
