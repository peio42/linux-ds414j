#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail

if [[ $# != 2 || ($2 != standard && $2 != diagnostic) ]]; then
    echo "Usage: $0 BUILD_DIR {standard|diagnostic}" >&2
    exit 2
fi
profile=$2

mac=${DS414J_MAC:-}
if [[ -n $mac ]]; then
    if [[ ! $mac =~ ^([[:xdigit:]]{2}:){5}[[:xdigit:]]{2}$ ]] ||
       (( (16#${mac:0:2} & 1) != 0 )) || [[ $mac == 00:00:00:00:00:00 ]]; then
        echo "DS414J_MAC must be a nonzero unicast address." >&2
        exit 2
    fi
fi

source_tree=$(cd -- "$(dirname -- "$0")/../../.." && pwd)
mkdir -p -- "$1"
build_dir=$(realpath -- "$1")
workspace=${DS414J_WORKSPACE:-}
if [[ -n $workspace ]]; then
    workspace=$(realpath -e -- "$workspace")
elif [[ $source_tree == */sources/linux && -d ${source_tree%/sources/linux}/project ]]; then
    workspace=${source_tree%/sources/linux}
fi
default_fw_dir="$source_tree/../barebox-ds414j/barebox-2011.06.0-qnap_ts_x31-gpl/fw"
default_deb_cache="$build_dir/deb-cache"
if [[ -n $workspace ]]; then
    default_fw_dir="$workspace/sources/barebox-qnap/fw"
    default_deb_cache="$workspace/downloads/packages/b4.7a"
fi
initramfs_dir="$source_tree/tools/ds414j/initramfs"
busybox=${DS414J_BUSYBOX:-"${workspace:?Set DS414J_WORKSPACE or DS414J_BUSYBOX}/downloads/inputs/busybox-arm-linux-gnueabi"}
busybox=$(realpath -e -- "$busybox")
if ! printf '%s  %s\n' \
    403e64f5267f1eb4ed576f337da49e990d887d513d188833c91dcdf412acb94f \
    "$busybox" | sha256sum -c --status; then
    echo "Unexpected DS414j BusyBox: $busybox" >&2
    exit 1
fi

# Fix build metadata independently of the workstation and build time.
export LC_ALL=C TZ=UTC DS414J_DEB_OFFLINE=1
export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-1795824000}"
export KBUILD_BUILD_TIMESTAMP
KBUILD_BUILD_TIMESTAMP=$(date -u --date="@$SOURCE_DATE_EPOCH" '+%Y-%m-%d %H:%M:%S UTC')
export KBUILD_BUILD_USER=ds414j KBUILD_BUILD_HOST=build KBUILD_BUILD_VERSION=1
manifest="$build_dir/initramfs.list"
userspace="$source_tree/tools/ds414j/userspace"
boot_dir="$build_dir/arch/arm/boot"
dtb_name=comcerto2000-ds414j.dtb
image_stem=ds414j-$profile
image_name="Linux DS414j $profile"
if [[ -n $mac || -n ${DS414J_SSH_PUBKEY:-} ]]; then
    image_stem+=-local
    image_name+=' local'
fi

# Assemble the initramfs from the source manifest and its individual inputs.
manifest_tmp=$(mktemp "$build_dir/initramfs.list.XXXXXX")
trap 'rm -f -- "$manifest_tmp"' EXIT
awk -v initramfs_dir="$initramfs_dir" -v busybox="$busybox" '
    $1 == "file" && $2 == "/init" { $3 = initramfs_dir $2 }
    $1 == "file" && $2 == "/bin/busybox" { $3 = busybox }
    { print }
' "$initramfs_dir/initramfs.list" > "$manifest_tmp"

for script in sr6-console sr6-run sr6-preflight sr6-integrity sr6-net; do
    printf 'file /bin/%s %s/%s 755 0 0\n' "$script" "$initramfs_dir" "$script" >> "$manifest_tmp"
done

applets=(cat cttyhack dmesg ls mount ps setsid uname grep ifconfig ip reboot ping sleep ping6 udhcpc)
for applet in "${applets[@]}"; do
    if ! grep -q "^slink /bin/$applet " "$manifest_tmp"; then
        printf 'slink /bin/%s busybox 777 0 0\n' "$applet" >> "$manifest_tmp"
    fi
done
fw_dir=${DS414J_PFE_FW_DIR:-"$default_fw_dir"}
fw_dir=$(realpath -- "$fw_dir")
fw_dest=/lib/firmware/mindspeed/ds414j/barebox-20140911
for dir in /lib /lib/firmware /lib/firmware/mindspeed /lib/firmware/mindspeed/ds414j "$fw_dest"; do
    printf 'dir %s 755 0 0\n' "$dir" >> "$manifest_tmp"
done

while read -r sha source dest; do
    if ! (cd -- "$fw_dir" && printf '%s  %s\n' "$sha" "$source" | sha256sum -c --status); then
        echo "Missing or unexpected DS414j Barebox firmware: $fw_dir/$source" >&2
        exit 1
    fi
    printf 'file %s/%s %s/%s 644 0 0\n' "$fw_dest" "$dest" "$fw_dir" "$source" >> "$manifest_tmp"
done <<'EOF'
1fb7f445a7a9879c829b7dea14e2221e84f37c2bc915f5bb53348019c79ade22 class_sbl_c2000_elf class.elf
72caaee009e738dac945996f532d54217720d62b1ea0ee02d64a9b0e322b5dd3 tmu_sbl_c2000_elf tmu.elf
5d8b1fcd47b6cca18719227f7654f4f9e315212638092848f9414bd3eae87843 util_c2000_elf util.elf
EOF

python3 "$userspace/stage-userspace.py" "${DS414J_DEB_CACHE:-$default_deb_cache}" \
    "$build_dir" >> "$manifest_tmp"
printf 'file /usr/sbin/lab-dhcp-event %s/lab-dhcp-event 755 0 0\n' \
    "$source_tree/tools/ds414j" >> "$manifest_tmp"
if ! cmp -s "$manifest_tmp" "$manifest"; then
    mv -- "$manifest_tmp" "$manifest"
fi

kmake=(make -C "$source_tree" O="$build_dir" ARCH=arm
       CROSS_COMPILE="${CROSS_COMPILE:-arm-linux-gnueabihf-}" LOCALVERSION=)
"${kmake[@]}" ds414j_defconfig

config=("$source_tree/scripts/config" --file "$build_dir/.config")
"${config[@]}" --set-str LOCALVERSION "-ds414j-$profile" --set-str INITRAMFS_SOURCE "$manifest"
if [[ $profile == diagnostic ]]; then
    "${config[@]}" --enable SYNOLOGY_DS414J_BOOT_DIAGNOSTICS --enable COMCERTO_PFE_DIAGNOSTICS \
        --enable DYNAMIC_DEBUG
fi
"${kmake[@]}" olddefconfig

required=(COMCERTO_PFE SYNOLOGY_DS414J_PFE_HANDOFF SYNOLOGY_DS414J_SMP
          SMP ARM_ERRATA_742230 ARM_ERRATA_742231 ARM_ERRATA_743622 ARM_ERRATA_751472
          ARM_ERRATA_754322 ARM_ERRATA_764369 UNIX98_PTYS INET_TCP_DIAG INET_UDP_DIAG
          IPV6 VLAN_8021Q MACVLAN EVENTFD PACKET)
if [[ $profile == diagnostic ]]; then
    required+=(SYNOLOGY_DS414J_BOOT_DIAGNOSTICS COMCERTO_PFE_DIAGNOSTICS DYNAMIC_DEBUG)
fi
for option in "${required[@]}"; do
    if ! grep -qx "CONFIG_${option}=y" "$build_dir/.config"; then
        echo "DS414j $profile requires CONFIG_${option}=y." >&2
        exit 1
    fi
done
for option in HOTPLUG_CPU ARM_LPAE ARM_PSCI CACHE_L2X0 NEON; do
    if grep -Eq "^CONFIG_${option}=[ym]$" "$build_dir/.config"; then
        echo "DS414j $profile requires CONFIG_${option} disabled." >&2
        exit 1
    fi
done
"${kmake[@]}" -j"${JOBS:-$(nproc)}" zImage "mindspeed/$dtb_name"

# Barebox stages at 0x10000000 then copies the payload into low DDR.
dtb_path="$build_dir/$image_stem.dtb"
payload="$build_dir/$image_stem-zImage-dtb"
candidate="$build_dir/$image_stem.uImage.tmp"
cp -- "$boot_dir/dts/mindspeed/$dtb_name" "$dtb_path"
if [[ -n $mac ]]; then
    IFS=: read -r -a mac_bytes <<< "$mac"
    fdtput -t bx "$dtb_path" /pfe@9c000000/ethernet-port \
        local-mac-address "${mac_bytes[@]}"
fi
cat "$boot_dir/zImage" "$dtb_path" > "$payload"
mkimage -A arm -O linux -T kernel -C none -a 0x06000000 -e 0x06000000 \
    -n "$image_name" -d "$payload" "$candidate"
python3 "$userspace/verify-uimage.py" "$candidate" "${mac:-00:00:00:00:00:00}" "$build_dir"
mv -f -- "$candidate" "$build_dir/$image_stem.uImage"
