#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
#
# Formats the firmware sources with clang-format (see .clang-format).
#
# Invoked by the "format" / "format-check" targets in CMakeLists.txt (main
# build) and test/host/CMakeLists.txt (host tests), or directly:
#
#   tools/format.sh            # reformat in place
#   tools/format.sh --check    # fail without touching anything
#
# Covers main/ and test/host/, skipping test/host/build/ generated files.

set -e

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
cd "$SCRIPT_DIR/.."

# The output differs between clang-format releases, so the check only means
# something with the pinned one. Install it with: pip install clang-format==23.1.5
REQUIRED_CLANG_FORMAT=23.1.5
if ! clang-format --version | grep -q "version $REQUIRED_CLANG_FORMAT"; then
    echo "format.sh: needs clang-format $REQUIRED_CLANG_FORMAT, found: $(clang-format --version)" >&2
    exit 1
fi

MODE="-i"
if [ "$1" = "--check" ]; then
    MODE="--dry-run --Werror"
fi

find main test/host \( -iname '*.c' -o -iname '*.h' \) -not -path '*/build/*' -print0 \
    | xargs -0 clang-format $MODE
