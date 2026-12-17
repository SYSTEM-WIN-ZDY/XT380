#!/bin/sh
set -eu

if [ "$#" -ne 1 ]; then
    echo "usage: $0 <image-root>" >&2
    exit 2
fi

root=$1
mkdir -p "$root/etc" "$root/usr/lib"

# Imported package roots may supply symlinks here. Replace the links themselves
# so neither path retains the package distribution's identity or follows a host path.
for path in "$root/etc/os-release" "$root/usr/lib/os-release"; do
    rm -f "$path"
    cp resources/etc/os-release "$path"
done
