#!/usr/bin/bash
# SPDX-License-Identifier: Apache-2.0
# linux-gui has already selected the user, working directory and X11 session.
if [[ -z ${DISPLAY-} || -z ${XAUTHORITY-} || ${HOME-} != /* ]]; then
    printf 'Wine requires an XJ380 desktop session.\n' >&2
    exit 1
fi
if [[ ${1-} != /* || ! -f $1 || ! -r $1 ]]; then
    printf 'Wine could not read the selected Windows program.\n' >&2
    exit 1
fi
. /apps/wine-tests/console.sh --x11 || exit 1
wine_init --desktop || exit $?
# The server may keep registry changes buffered until exit. Verify the
# installed files and C: mapping before handing over any application argv.
if ! wine_prefix_installed; then
    printf 'Wine did not finish installing the prefix. See %s/wine-data/wineboot.log\n' "$HOME" >&2
    exit 1
fi
# Keep the complete argv vector. A filename must never become shell syntax.
exec "$WINELOADER" "$@"
