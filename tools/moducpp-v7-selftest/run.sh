#!/usr/bin/env bash
# Self-test for the V7.0 ModuCPP syntax: transpiler diagnostics, then a feature script compiled by
# the real ScriptCompiler and run against a stub ScriptContext. Needs g++ and the submodules, not
# an engine build.
#
# Usage: tools/moducpp-v7-selftest/run.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
WORK="${TMPDIR:-/tmp}/modularity-moducpp-v7-selftest"
CXX="${CXX:-g++}"
command -v ccache >/dev/null && CXX="ccache $CXX"
cd "$ROOT"
mkdir -p "$WORK"

FLAGS=(-std=c++23 -O1 -w -pthread -DMODU_SCRIPTING=1 -DMODULARITY_HAS_VULKAN=0 "-DMODULARITY_SOURCE_DIR=\"$ROOT\"")
for dir in src include src/ThirdParty/{glad,glm,ModuGUI,ModuGUI/backends,glfw/include,ModuGuizmo}; do
    FLAGS+=(-I "$ROOT/$dir")
done

compile() { $CXX "${FLAGS[@]}" -c "$1" -o "$WORK/$(basename "$1" .cpp).o"; }
pids=()
for source in src/{ModuCPPTranspiler,ScriptCompiler,ModuCPPLanguagePack,EmbeddedScript,XR/XRInput,XR/XRSettings}.cpp \
              tools/moducpp-v7-selftest/{syntax_test,runtime_test}.cpp; do
    compile "$source" & pids+=($!)
done
for pid in "${pids[@]}"; do wait "$pid"; done

cd "$WORK"
$CXX syntax_test.o ModuCPPTranspiler.o ScriptCompiler.o ModuCPPLanguagePack.o EmbeddedScript.o -pthread -ldl -o syntax_test
# The host exports its stubs to the script; engine calls neither uses stay unresolved.
$CXX -rdynamic runtime_test.o XRInput.o XRSettings.o -ldl -Wl,--unresolved-symbols=ignore-all -o runtime_test

./syntax_test "$ROOT" "$WORK"
./runtime_test "$(cat script.txt)"
