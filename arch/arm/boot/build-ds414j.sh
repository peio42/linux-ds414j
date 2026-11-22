#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail

if (( $# < 2 || $# > 3 )) || [[ ${3:-pfe-a1} != pfe-a1 ]]; then
    echo "Usage: $0 BUILD_DIR BUSYBOX_INITRAMFS_DIR [pfe-a1]" >&2
    exit 2
fi

source_tree=$(cd -- "$(dirname -- "$0")/../../.." && pwd)
mkdir -p -- "$1"
build_dir=$(realpath -- "$1")
initramfs_dir=$(realpath -- "$2")
manifest="$build_dir/initramfs.list"
boot_dir="$build_dir/arch/arm/boot"
dtb_name=comcerto2000-ds414j.dtb
payload="$build_dir/ds414j-zImage-dtb"
uimage="$build_dir/ds414j.uImage"
image_name='Linux 7.3.5 DS414j'
if [[ ${3:-} == pfe-a1 ]]; then
    dtb_name=comcerto2000-ds414j-pfe-a1.dtb
    uimage="$build_dir/ds414j-pfe-a1.uImage"
    image_name='Linux 7.3.5 DS414j PFE A1'
fi
dtb="$boot_dir/dts/mindspeed/$dtb_name"

# Reuse the manifest and files from the working Syno Rebirth initramfs.
manifest_tmp=$(mktemp "$build_dir/initramfs.list.XXXXXX")
trap 'rm -f -- "$manifest_tmp"' EXIT
awk -v initramfs_dir="$initramfs_dir" '
    $1 == "file" && ($2 == "/init" || $2 == "/bin/busybox") {
        $3 = initramfs_dir $2
    }
    { print }
' "$initramfs_dir/initramfs.list" > "$manifest_tmp"

for applet in cat cttyhack dmesg ls mount ps setsid uname; do
    if ! grep -q "^slink /bin/$applet " "$manifest_tmp"; then
        printf 'slink /bin/%s busybox 777 0 0\n' "$applet" >> "$manifest_tmp"
    fi
done
if ! cmp -s "$manifest_tmp" "$manifest"; then
    mv -- "$manifest_tmp" "$manifest"
fi

kmake=(make -C "$source_tree" O="$build_dir" ARCH=arm
       CROSS_COMPILE="${CROSS_COMPILE:-arm-linux-gnueabihf-}" LOCALVERSION=)
"${kmake[@]}" ds414j_defconfig
"$source_tree/scripts/config" --file "$build_dir/.config" \
    --set-str INITRAMFS_SOURCE "$manifest"
if [[ ${3:-} == pfe-a1 ]]; then
    "$source_tree/scripts/config" --file "$build_dir/.config" \
        --set-str LOCALVERSION "-ds414j-pfe-a1"
fi
"${kmake[@]}" olddefconfig
"${kmake[@]}" -j"${JOBS:-$(nproc)}" zImage "mindspeed/$dtb_name"

# Stage in the known 4 MiB DDR window at 0x10000000. Barebox copies the
# payload to 0x06000000 so the decompressor runs within the first 128 MiB.
cat "$boot_dir/zImage" "$dtb" > "$payload"
if (( $(stat -c %s -- "$payload") + 64 > 0x400000 )); then
    echo "The uImage exceeds the DS414j's 4 MiB TFTP staging window." >&2
    exit 1
fi

mkimage -A arm -O linux -T kernel -C none -a 0x06000000 -e 0x06000000 \
    -n "$image_name" -d "$payload" "$uimage"
