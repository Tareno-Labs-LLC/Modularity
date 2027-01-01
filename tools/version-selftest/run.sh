#!/usr/bin/env bash
# Self-test for src/EngineVersion.h: label order, older spellings, package minimums.
# Needs only a C++ compiler; no engine build.
set -euo pipefail
cd "$(dirname "$0")"
BUILD_DIR="$(mktemp -d)"
trap 'rm -rf "${BUILD_DIR:?}"' EXIT
"${CXX:-g++}" -std=c++14 -Wall -Wextra -Werror -I ../../src version_test.cpp -o "$BUILD_DIR/version_test"
"$BUILD_DIR/version_test"
