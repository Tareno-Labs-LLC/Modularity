#!/usr/bin/env bash
# Self-test for baked GI files (src/GIBakeFile.*): packed and plain bakes, damaged files,
# background reading. GIBakeFile.cpp is compiled here with AddressSanitizer; the rest comes
# from the already-built build/libcore.a, so run ./build.sh first.
#
# Usage: tools/gibake-selftest/run.sh
#        tools/gibake-selftest/run.sh --pack in.modugi out.modugi   rewrite a bake packed (lossless)
set -euo pipefail
REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD_DIR="${TMPDIR:-/tmp}/modularity-gibake-selftest"
NINJA_FILE="$REPO_ROOT/build/build.ninja"
if [[ ! -f "$REPO_ROOT/build/libcore.a" || ! -f "$NINJA_FILE" ]]; then
    echo "error: build/libcore.a not found - build the engine first (./build.sh)" >&2
    exit 1
fi
# The editor target's own link line, as in moduobj-selftest.
LINK_LIBS="$(grep -m1 '^build Modularity:' -A 8 "$NINJA_FILE" \
             | grep -oE 'LINK_LIBRARIES = .*' | head -1 | cut -c18-)"
# Split as a shell would: paths are quoted when the checkout has a space in its name.
mapfile -t LIBS < <(xargs -n1 printf '%s\n' <<< "$LINK_LIBS")
export LD_LIBRARY_PATH="$REPO_ROOT/build${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
FLAGS=(-O1 -g -fsanitize=address,undefined)
MODE=test
if [[ "${1:-}" == "--pack" ]]; then
    FLAGS=(-O2)
    MODE=pack
    IN="$(realpath "$2")"
    OUT="$(realpath -m "$3")"
fi
mkdir -p "$BUILD_DIR"
# Paths in LINK_LIBRARIES are relative to the build directory.
(cd "$REPO_ROOT/build" && "${CXX:-g++}" -std=c++17 "${FLAGS[@]}" -pthread \
    -I "$REPO_ROOT/src" -I "$REPO_ROOT/include" -I "$REPO_ROOT/src/ThirdParty/glm" \
    -I "$REPO_ROOT/src/ThirdParty/glfw/include" -I "$REPO_ROOT/src/ThirdParty/glad" \
    -I "$REPO_ROOT/src/ThirdParty/ModuGUI" \
    "$REPO_ROOT/tools/gibake-selftest/gibake_test.cpp" "$REPO_ROOT/src/GIBakeFile.cpp" \
    -o "$BUILD_DIR/gibake_$MODE" -Wl,--start-group "${LIBS[@]}" -Wl,--end-group)
if [[ "$MODE" == pack ]]; then
    "$BUILD_DIR/gibake_pack" --pack "$IN" "$OUT"
else
    "$BUILD_DIR/gibake_test" "$BUILD_DIR/selftest.modugi"
fi
