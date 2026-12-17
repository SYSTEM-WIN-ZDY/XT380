#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
set -eu

module_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P)
root=$(CDPATH= cd -- "$module_dir/../.." && pwd -P)

if [ "$module_dir" != "$root/kmod/gpu" ] || [ ! -f "$root/tools/gen_ninja.py" ]; then
    printf '%s\n' 'Place this submodule at kmod/gpu in an XJ380 or OpenXJ380 checkout before building.' >&2
    exit 1
fi

cd -- "$root"
ninja_command=ninja
if [ -x ./ninja ]; then
    ninja_command=./ninja
elif [ -x ../ninja ] && [ "$root" = "$(CDPATH= cd -- ../OpenXJ380 && pwd -P)" ]; then
    ninja_command=../ninja
    if [ -e ../.dontclean ] || [ -L ../.dontclean ]; then
        printf '%s\n' "Workspace is in use ($root/../.dontclean)." >&2
        exit 1
    fi
fi
if [ -e .dontclean ] || [ -L .dontclean ]; then
    printf '%s\n' "Workspace is in use ($root/.dontclean)." >&2
    exit 1
fi
python3 tools/gen_ninja.py --out build.ninja
exec "$ninja_command" -f build.ninja "$@" out/gpu.sys
