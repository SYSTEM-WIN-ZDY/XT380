#!/bin/sh
set -eu

if [ "$#" -ne 5 ] && [ "$#" -ne 6 ]; then
    echo "usage: $0 <iso-root> <bootx64.efi> <installer-kernel.krl> <installer-root.pak> <system-payload.pak> [boot-root]" >&2
    exit 2
fi

iso_root=$1
boot_efi=$2
kernel=$3
installer_root=$4
system_payload=$5
boot_files=${6-}
if [ -n "$boot_files" ]; then
    for f in "$boot_files/EFI/XJ380/BOOTX64.EFI" "$boot_files/EFI/XJ380/kernel.krl"; do
        if [ ! -f "$f" ]; then
            echo "missing independent boot file: $f" >&2
            exit 1
        fi
    done
fi
out_iso=XJ380-installer.iso
wine_index=
wine_profile=${WINE_INSTALLER:-0}
case "$wine_profile" in
    0) ;;
    1|complete)
        if [ -z "$boot_files" ]; then
            echo "Wine installer requires independent boot files" >&2
            exit 1
        fi
        if [ "$wine_profile" = 1 ]; then
            out_iso=${INSTALLER_ISO_OUTPUT:-XJ380-installer-wine.iso}
        fi
        ;;
    *)
        echo "WINE_INSTALLER must be 0, 1 or complete" >&2
        exit 2
        ;;
esac
esp_img="$iso_root/EFI/BOOT/efiboot.img"

for f in "$boot_efi" "$kernel" "$installer_root" "$system_payload"; do
    if [ ! -f "$f" ]; then
        echo "missing installer input: $f" >&2
        exit 1
    fi
done

# Reject unbootable packages before touching staging or an existing ISO.
set -- "$installer_root" "$system_payload"
if [ "$wine_profile" != 0 ]; then
    index_dir=$(mktemp -d)
    wine_index="$index_dir/system-index.metadata"
    set -- "$@" --wine "$boot_files" "$out_iso" "$iso_root" "$wine_index"
    if [ "$wine_profile" = complete ]; then
        set -- "$@" --complete
    fi
fi
tmp_iso=
cleanup() {
    if [ -n "$tmp_iso" ]; then rm -f "$tmp_iso"; fi
    if [ -n "$wine_index" ]; then
        rm -f "$wine_index"
        rmdir "$index_dir"
    fi
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
python3 "$(dirname "$0")/check_installer_payloads.py" "$@"

if ! command -v xorriso >/dev/null 2>&1; then
    echo "xorriso is required to build the UEFI installer ISO" >&2
    exit 1
fi
if ! command -v mcopy >/dev/null 2>&1 || ! command -v mmd >/dev/null 2>&1; then
    echo "mtools is required to build the UEFI installer ISO" >&2
    exit 1
fi
if ! command -v mkfs.vfat >/dev/null 2>&1; then
    echo "dosfstools mkfs.vfat is required to build the UEFI installer ISO" >&2
    exit 1
fi

rm -rf "$iso_root"
mkdir -p "$iso_root/EFI/BOOT"
# Build inputs may be symlinks to another output directory. The ISO needs the file bytes.
cp -aL "$boot_efi" "$iso_root/EFI/BOOT/BOOTX64.EFI"
stream_index="$iso_root/system-index.pak"
if [ -n "$wine_index" ]; then
    index_metadata="$wine_index"
else
    index_metadata="$iso_root/system-index.metadata"
    python3 "$(dirname "$0")/make_installer_stream_index.py" prepare \
        --source "$system_payload" --output "$index_metadata"
fi

file_mode=0
if [ -f "$index_metadata" ] && [ -n "$boot_files" ]; then
    # Publish an ordinary ISO tree for extraction-based USB writers. The boot
    # image carries only the bounded bootstrap, not a second system payload.
    file_mode=1
    mkdir -p "$iso_root/installer/boot-files/EFI/XJ380" "$iso_root/boot"
    cp -aL "$kernel" "$iso_root/installer/installer-kernel.elf"
    cp -aL "$installer_root" "$iso_root/installer/installer-root.pak"
    cp -aL "$system_payload" "$iso_root/installer/system-payload.pak"
    cp -aL "$boot_files/EFI/XJ380/BOOTX64.EFI" "$iso_root/installer/boot-files/EFI/XJ380/BOOTX64.EFI"
    cp -aL "$boot_files/EFI/XJ380/kernel.krl" "$iso_root/installer/boot-files/EFI/XJ380/kernel.krl"
    stream_index="$iso_root/installer/system-index.pak"
    python3 "$(dirname "$0")/make_installer_stream_index.py" files \
        --source "$index_metadata" --payload "$system_payload" --output "$stream_index" --boot-root "$boot_files"
    esp_img="$iso_root/boot/efiboot.img"
fi

payload_bytes=$(wc -c < "$boot_efi")
for f in "$kernel" "$installer_root"; do
    payload_bytes=$((payload_bytes + $(wc -c < "$f")))
done
if [ "$file_mode" -eq 0 ]; then
    payload_bytes=$((payload_bytes + $(wc -c < "$system_payload")))
fi
if [ -f "$index_metadata" ]; then
    # Include metadata plus a bounded worst-case source-extent table before
    # formatting; binding the index never moves the already copied data file.
    payload_bytes=$((payload_bytes + $(wc -c < "$index_metadata") + 65536 * 24))
fi
# Size by logical bytes, including sparse files. FAT tables grow with volume
# size, so reserve 2% plus 8 MiB rather than a fixed allowance for large media.
if [ -n "$boot_files" ] && [ "$file_mode" -eq 0 ]; then
    payload_bytes=$((payload_bytes + $(wc -c < "$boot_files/EFI/XJ380/BOOTX64.EFI") + $(wc -c < "$boot_files/EFI/XJ380/kernel.krl") + 65536))
fi
payload_mib=$(( (payload_bytes + 1048575) / 1048576 ))
esp_mib=$(( payload_mib + (payload_mib + 49) / 50 + 8 ))
if [ "$esp_mib" -lt 64 ]; then
    esp_mib=64
fi

dd if=/dev/zero of="$esp_img" bs=1M count="$esp_mib" status=none
mkfs.vfat -F 32 "$esp_img" >/dev/null
mmd -i "$esp_img" ::EFI ::EFI/BOOT ::installer
mcopy -i "$esp_img" "$iso_root/EFI/BOOT/BOOTX64.EFI" ::EFI/BOOT/BOOTX64.EFI
mcopy -i "$esp_img" "$kernel" ::installer/installer-kernel.elf
mcopy -i "$esp_img" "$installer_root" ::installer/installer-root.pak
if [ "$file_mode" -eq 0 ]; then
    mcopy -i "$esp_img" "$system_payload" ::installer/system-payload.pak
fi
boot_index_flag=
if [ -n "$boot_files" ] && [ "$file_mode" -eq 0 ]; then
    mmd -i "$esp_img" ::installer/boot-files ::installer/boot-files/EFI ::installer/boot-files/EFI/XJ380
    mcopy -i "$esp_img" "$boot_files/EFI/XJ380/BOOTX64.EFI" ::installer/boot-files/EFI/XJ380/BOOTX64.EFI
    mcopy -i "$esp_img" "$boot_files/EFI/XJ380/kernel.krl" ::installer/boot-files/EFI/XJ380/kernel.krl
    boot_index_flag=--boot-files
fi
if [ -f "$index_metadata" ]; then
    if [ "$file_mode" -eq 0 ]; then
        python3 "$(dirname "$0")/make_installer_stream_index.py" bind \
            --source "$index_metadata" --image "$esp_img" --output "$stream_index" $boot_index_flag
    fi
    mcopy -i "$esp_img" "$stream_index" ::installer/system-index.pak
    rm -f "$index_metadata"
    if [ "$file_mode" -eq 0 ]; then
        rm -f "$stream_index"
    fi
fi

tmp_iso="${out_iso}.tmp.$$"
# Optical and raw USB firmware share the bootstrap FAT. Version 3 resolves
# payload files from the outer ISO or the FAT created by an ISO-mode writer.
boot_image=${esp_img#"$iso_root/"}
xorriso -as mkisofs \
    -iso-level 3 \
    -R -J \
    -V XJ380_INSTALLER \
    -eltorito-alt-boot \
    -e "$boot_image" \
    -no-emul-boot \
    -efi-boot-part --efi-boot-image \
    -o "$tmp_iso" \
    "$iso_root" >/dev/null
mv -f "$tmp_iso" "$out_iso"

echo "$out_iso"
