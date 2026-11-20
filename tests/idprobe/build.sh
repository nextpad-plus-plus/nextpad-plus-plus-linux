#!/bin/sh
# Build IdProbe.so against the app headers + vendored Scintilla.
set -e
root=$(cd "$(dirname "$0")/../.." && pwd)
gcc -std=c11 -Wall -Wextra -shared -fPIC \
    -I "$root/src" -I "$root/scintilla/include" -I "$root/scintilla/gtk4" \
    "$root/tests/idprobe/IdProbe.c" \
    $(pkg-config --cflags gtk4) \
    -L "$root/scintilla/bin" -lscintilla -Wl,-rpath,"$root/scintilla/bin" \
    -o "$root/tests/idprobe/IdProbe.so"
echo "built $root/tests/idprobe/IdProbe.so"
