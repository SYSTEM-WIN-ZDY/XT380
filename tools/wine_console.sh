# SPDX-License-Identifier: Apache-2.0
# Source this file from BusyTerm's Bash in the optional Wine image.
export WINEARCH=win64 WINEPREFIX="$HOME/wine-data/prefix" LC_ALL=C.UTF-8
export WINESERVER=/usr/lib/wine/wineserver64 WINELOADER=/usr/lib/wine/wine64
unset LD_PRELOAD LD_LIBRARY_PATH WAYLAND_DISPLAY
# The desktop launcher already authenticated a private Xwayland display.
if [[ ${1-} != --x11 ]]; then
    unset DISPLAY XAUTHORITY
fi

wine_prepare()
{
    local parent="$HOME/wine-data" system32 directory
    # The staged home may retain a host UID. Create the prefix's immediate
    # parent as the guest user so Wine can enforce its ownership checks.
    if [[ ! -d "$parent" ]]; then
        /apps/busybox/busybox mkdir -m 700 "$parent" || [[ -d "$parent" ]] || return 1
    fi
    [[ -O "$parent" && ! -L "$parent" ]] || return 1
    # Debian's user32 imports the MinGW zlib DLL. It is not among the
    # builtin PE modules installed by wine.inf on this image.
    system32="$WINEPREFIX/drive_c/windows/system32"
    # No path used for the bootstrap copy may redirect it outside the prefix.
    # Wine itself owns the expected drive links under dosdevices.
    for directory in "$WINEPREFIX" "$WINEPREFIX/drive_c" "$WINEPREFIX/drive_c/windows" "$system32" \
                     "$WINEPREFIX/dosdevices"; do
        [[ ! -L "$directory" ]] || return 1
        [[ ! -e "$directory" || ( -d "$directory" && -O "$directory" ) ]] || return 1
    done
    [[ ! -L "$system32/zlib1.dll" ]] || return 1
    if [[ ! -e "$system32/zlib1.dll" ]]; then
        /apps/busybox/busybox mkdir -p "$system32" || return 1
        /apps/busybox/busybox cp /usr/lib/x86_64-linux-gnu/wine/x86_64-windows/zlib1.dll "$system32/" || return 1
    fi
}

wine_prefix_installed()
{
    local system32="$WINEPREFIX/drive_c/windows/system32"
    [[ -s "$system32/zlib1.dll" && -s "$system32/kernel32.dll" &&
       -L "$WINEPREFIX/dosdevices/c:" && "$WINEPREFIX/dosdevices/c:" -ef "$WINEPREFIX/drive_c" &&
       -s "$WINEPREFIX/.update-timestamp" ]]
}

wine_init()
{
    local status fresh=0 log="$HOME/wine-data/wineboot.log" drive="$WINEPREFIX/dosdevices/c:"
    local -a client=(wineboot.exe -i)
    # Record this before wine_prepare creates the zlib directory. A partial
    # prefix and an explicit console wine_init both need the repair command.
    if [[ ${1-} == --desktop && ! -e "$WINEPREFIX" ]]; then
        fresh=1
        client=('C:\windows\system32\cmd.exe' /d /c exit 0)
    fi
    wine_prepare || return 1
    if [[ ${1-} == --desktop && -s "$WINEPREFIX/system.reg" && -s "$WINEPREFIX/user.reg" ]] &&
        wine_prefix_installed; then
        return 0
    fi
    [[ ! -L "$log" ]] || return 1
    # Allow wineboot to create a missing drive, but never run a repair
    # through an existing C: mapping that points outside this prefix.
    if [[ -L "$drive" || -e "$drive" ]]; then
        [[ -L "$drive" && "$drive" -ef "$WINEPREFIX/drive_c" ]] || return 1
    fi
    # Debian's automatic server uses -p0. Keep a new desktop server alive
    # across the gap between the bootstrap client and the selected program.
    # A concurrent launcher may already own the server. In that case, or if
    # prestarting fails, let the loader connect or start it as usual.
    if (( fresh )); then
        "$WINESERVER" -p2 || true
    fi
    # Wine 10 already runs wineboot for the first client. Use a fixed,
    # absolute command with AutoRun disabled so the selected program never
    # participates in bootstrap or its retry.
    "$WINELOADER" "${client[@]}" 2>"$log" && return 0
    status=$?
    # Wine 10's first client waits five minutes. On slow disks the server
    # may still be copying the DLLs required by start.exe at that point.
    if [[ $status == 53 && $(< "$log") == *"boot event wait timed out"* ]]; then
        printf 'Wine is still installing files. Waiting for wineserver before retrying wineboot.\n' >&2
        "$WINESERVER" -w || return $?
        "$WINELOADER" wineboot.exe -i
        return $?
    fi
    printf 'Wine initialization exited with status %s. See %s\n' "$status" "$log" >&2
    return "$status"
}
