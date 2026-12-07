#!/usr/bin/env bash
# Build the focused GTK test against a real Scintilla library. Set
# NPP_SCINTILLA_LIB to use the library from an installed release.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
sci=${NPP_SCINTILLA_SOURCE:-"$root/scintilla"}
lib=${NPP_SCINTILLA_LIB:-"$sci/bin/libscintilla.so"}
build=${NPP_SPLIT_TEST_BUILD:-"$root/build/split-test"}
mkdir -p "$build"
read -r -a gtk_flags <<< "$(pkg-config --cflags --libs gtk4)"
read -r -a extra_flags <<< "${CFLAGS:-}"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -Wno-deprecated-declarations -g \
    "${extra_flags[@]}" -I"$root/src" -I"$sci/include" -I"$sci/gtk4" \
    "$root/tests/split_view_test.c" "$root/src/split.c" \
    "$lib" -Wl,-rpath,"$(dirname -- "$lib")" "${gtk_flags[@]}" \
    -o "$build/split-view-test"
GTK_A11Y=none GSK_RENDERER=cairo dbus-run-session -- xvfb-run -a "$build/split-view-test"
