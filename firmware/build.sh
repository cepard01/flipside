#!/usr/bin/env bash
#
# build.sh — Cross-compile Flipside firmware for JieLi pi32v2
#
# Usage:
#   JIELI_ROOT=/path/to/jieli/toolchain ./build.sh
#
# Output: build/flipside.bin (raw binary, ready to package into .fwsc)
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

JIELI_ROOT="${JIELI_ROOT:-/opt/jieli/common}"
BUILD_DIR="$SCRIPT_DIR/build"

if [[ ! -x "$JIELI_ROOT/bin/clang" ]]; then
    echo "ERROR: JieLi toolchain not found at $JIELI_ROOT/bin/clang" >&2
    echo "  Set JIELI_ROOT to the toolchain directory (e.g. /opt/jieli/common)" >&2
    exit 1
fi

make cross JIELI_ROOT="$JIELI_ROOT"

echo
echo "Build complete: $BUILD_DIR/flipside.bin"
echo "Next: package with tools/make_fwsc.py to create flipside.fwsc"
