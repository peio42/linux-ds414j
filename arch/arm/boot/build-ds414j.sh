#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail

profile=${3:-}
h23=false
smp2b=false
smp3=false
smp4=false
smp5=false
smp6=false
smp_diag=false
no742230=false
if [[ $# == 2 && ($2 == smp6 || $2 == smp6-diag || $2 == smp6-no742230) ]]; then
    smp6=true
    if [[ $2 == smp6-diag ]]; then
        smp_diag=true
    elif [[ $2 == smp6-no742230 ]]; then
        no742230=true
    fi
fi
if $smp6 || [[ $# == 2 && $2 == smp5 ]]; then
    smp5=true
fi
if $smp5 || [[ $# == 2 && $2 == smp4 ]]; then
    smp4=true
fi
if $smp4 || [[ $# == 2 && $2 == smp3 ]]; then
    smp3=true
fi
if [[ $# == 2 && $2 == smp2b-observe ]]; then
    smp2b=true
fi
if $smp3 || $smp2b || [[ $# == 2 && $2 == pfe-h2.3 ]]; then
    h23=true
    # H2.3 changes the pre-decompression hook, with the B4.7c.1 payload profile.
    profile=pfe-b4.7c.1
fi
if (( $# < 2 || $# > 3 )) ||
    [[ -n $profile && $profile != pfe-a1 && $profile != pfe-axi-reset-test &&
       $profile != pfe-b4.1 && $profile != pfe-b4.2 && $profile != pfe-b4.3 && $profile != pfe-b4.4 &&
       $profile != pfe-b4.5a && $profile != pfe-b4.5b &&
       $profile != pfe-b4.5b.1 && $profile != pfe-h1 &&
       $profile != pfe-b4.6a && $profile != pfe-b4.6b &&
       $profile != pfe-b4.6c && $profile != pfe-b4.7a &&
       $profile != pfe-b4.7b && $profile != pfe-b4.7c && $profile != pfe-b4.7c.1 && $profile != reboot-hold ]]; then
    echo "Usage: $0 BUILD_DIR BUSYBOX_INITRAMFS_DIR [pfe-a1|pfe-axi-reset-test|pfe-b4.1|pfe-b4.2|pfe-b4.3|pfe-b4.4|pfe-b4.5a|pfe-b4.5b|pfe-b4.5b.1|pfe-h1|pfe-b4.6a|pfe-b4.6b|pfe-b4.6c|pfe-b4.7a|pfe-b4.7b|pfe-b4.7c|pfe-b4.7c.1|reboot-hold]" >&2
    echo "       $0 BUILD_DIR {pfe-h2.3|smp2b-observe|smp3|smp4|smp5|smp6|smp6-diag|smp6-no742230}" >&2
    exit 2
fi

mac=${DS414J_MAC:-}
if [[ -n $mac ]]; then
    if [[ ($profile != pfe-b4.6b && $profile != pfe-b4.6c && $profile != pfe-b4.7a && $profile != pfe-b4.7b && $profile != pfe-b4.7c && $profile != pfe-b4.7c.1) ||
          ! $mac =~ ^([[:xdigit:]]{2}:){5}[[:xdigit:]]{2}$ ]]; then
        echo "DS414J_MAC needs six hex octets and a supported networking profile." >&2
        exit 2
    fi
    if (( (16#${mac:0:2} & 1) != 0 )) || [[ $mac == 00:00:00:00:00:00 ]]; then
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
if $h23; then
    initramfs_dir="$source_tree/tools/ds414j/initramfs"
    busybox=${DS414J_BUSYBOX:-"${workspace:?Set DS414J_WORKSPACE or DS414J_BUSYBOX}/downloads/inputs/busybox-arm-linux-gnueabi"}
    busybox=$(realpath -e -- "$busybox")
    if ! printf '%s  %s\n' \
        403e64f5267f1eb4ed576f337da49e990d887d513d188833c91dcdf412acb94f \
        "$busybox" | sha256sum -c --status; then
        echo "Unexpected H2.3 BusyBox: $busybox" >&2
        exit 1
    fi

    # Fix build metadata independently of the workstation and build time.
    export LC_ALL=C TZ=UTC DS414J_DEB_OFFLINE=1
    export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-1795824000}"
    export KBUILD_BUILD_TIMESTAMP
    KBUILD_BUILD_TIMESTAMP=$(date -u --date="@$SOURCE_DATE_EPOCH" '+%Y-%m-%d %H:%M:%S UTC')
    export KBUILD_BUILD_USER=ds414j KBUILD_BUILD_HOST=build KBUILD_BUILD_VERSION=1
else
    initramfs_dir=$(realpath -- "$2")
    busybox="$initramfs_dir/bin/busybox"
fi
manifest="$build_dir/initramfs.list"
dev_tools="$source_tree/tools/ds414j/b4.7a"
staging_bytes=0x400000
boot_dir="$build_dir/arch/arm/boot"
dtb_name=comcerto2000-ds414j.dtb
image_stem=ds414j
image_name='Linux 7.3.5 DS414j'
case "$profile" in
pfe-a1)
    dtb_name=comcerto2000-ds414j-pfe-a1.dtb
    image_stem=ds414j-pfe-a1
    image_name='Linux 7.3.5 DS414j PFE A1'
    ;;
pfe-axi-reset-test)
    dtb_name=comcerto2000-ds414j-pfe-axi-reset-test.dtb
    image_stem=ds414j-pfe-axi-reset-test
    image_name='Linux 7.3.5 DS414j AXI held'
    ;;
pfe-b4.1)
    dtb_name=comcerto2000-ds414j-pfe-b4.1.dtb
    image_stem=ds414j-pfe-b4.1
    image_name='Linux 7.3.5 DS414j PFE B4.1'
    ;;
pfe-b4.2)
    dtb_name=comcerto2000-ds414j-pfe-b4.2.dtb
    image_stem=ds414j-pfe-b4.2
    image_name='Linux 7.3.5 DS414j PFE B4.2'
    ;;
pfe-b4.3)
    dtb_name=comcerto2000-ds414j-pfe-b4.3.dtb
    image_stem=ds414j-pfe-b4.3
    image_name='Linux 7.3.5 DS414j PFE B4.3'
    ;;
pfe-b4.4)
    dtb_name=comcerto2000-ds414j-pfe-b4.4.dtb
    image_stem=ds414j-pfe-b4.4
    image_name='Linux 7.3.5 DS414j PFE B4.4'
    ;;
pfe-b4.5a)
    dtb_name=comcerto2000-ds414j-pfe-b4.5a.dtb
    image_stem=ds414j-pfe-b4.5a
    image_name='Linux 7.3.5 DS414j PFE B4.5a'
    ;;
pfe-b4.5b)
    dtb_name=comcerto2000-ds414j-pfe-b4.5b.dtb
    image_stem=ds414j-pfe-b4.5b
    image_name='Linux 7.3.5 DS414j PFE B4.5b'
    ;;
pfe-b4.5b.1)
    dtb_name=comcerto2000-ds414j-pfe-b4.5b.dtb
    image_stem=ds414j-pfe-b4.5b.1
    image_name='Linux 7.3.5 DS414j PFE B4.5b.1'
    ;;
pfe-h1)
    dtb_name=comcerto2000-ds414j-pfe-h1.dtb
    image_stem=ds414j-pfe-h1
    image_name='Linux 7.3.5 DS414j PFE H1'
    ;;
pfe-b4.6a)
    dtb_name=comcerto2000-ds414j-pfe-b4.6a.dtb
    image_stem=ds414j-pfe-b4.6a
    image_name='Linux 7.3.5 DS414j PFE B4.6a'
    ;;
pfe-b4.6b)
    dtb_name=comcerto2000-ds414j-pfe-b4.6a.dtb
    image_stem=ds414j-pfe-b4.6b
    image_name='Linux 7.3.5 DS414j PFE B4.6b'
    ;;
pfe-b4.6c)
    dtb_name=comcerto2000-ds414j-pfe-b4.6c.dtb
    image_stem=ds414j-pfe-b4.6c
    image_name='Linux 7.3.5 DS414j PFE B4.6c'
    ;;
pfe-b4.7a|pfe-b4.7b|pfe-b4.7c|pfe-b4.7c.1)
    dtb_name=comcerto2000-ds414j-pfe-b4.6c.dtb
    image_stem=ds414j-$profile
    image_name="Linux DS414j PFE B${profile#pfe-b}"
    staging_bytes=0x1000000
    if $h23; then
        image_stem=ds414j-pfe-h2.3
        image_name='Linux DS414j PFE H2.3'
    fi
    if $smp2b; then
        image_stem=ds414j-smp2b-observe
        image_name='Linux DS414j SMP2b'
    fi
    if $smp3; then
        dtb_name=comcerto2000-ds414j-smp3.dtb
        image_stem=ds414j-smp3
        image_name='Linux DS414j SMP3'
    fi
    if $smp4; then
        dtb_name=comcerto2000-ds414j-smp4.dtb
        image_stem=ds414j-smp4
        image_name='Linux DS414j SMP4'
    fi
    if $smp5; then
        image_stem=ds414j-smp5
        image_name='Linux DS414j SMP5'
    fi
    if $smp6; then
        image_stem=ds414j-$2
        image_name='Linux DS414j SMP6'
        if $smp_diag; then
            image_name+=' diag'
        elif $no742230; then
            image_name+=' C'
        fi
    fi
    if [[ -n $mac || -n ${DS414J_SSH_PUBKEY:-} ]]; then
        image_stem+=-local
        image_name+=' local'
    fi
    ;;
reboot-hold)
    dtb_name=comcerto2000-ds414j-reboot-hold.dtb
    image_stem=ds414j-reboot-hold
    image_name='Linux 7.3.5 DS414j reboot HOLD'
    ;;
esac
dtb_targets=("mindspeed/$dtb_name")
control_dtb=comcerto2000-ds414j-pfe-axi-reset-control.dtb
hold_dtb=comcerto2000-ds414j-pfe-hold.dtb
if [[ $profile == pfe-axi-reset-test ]]; then
    dtb_targets+=("mindspeed/$control_dtb")
elif [[ $profile == pfe-b4.1 ]]; then
    dtb_targets+=("mindspeed/$hold_dtb")
fi

# Assemble the initramfs from the source manifest and its individual inputs.
manifest_tmp=$(mktemp "$build_dir/initramfs.list.XXXXXX")
trap 'rm -f -- "$manifest_tmp"' EXIT
awk -v initramfs_dir="$initramfs_dir" -v busybox="$busybox" '
    $1 == "file" && $2 == "/init" { $3 = initramfs_dir $2 }
    $1 == "file" && $2 == "/bin/busybox" { $3 = busybox }
    { print }
' "$initramfs_dir/initramfs.list" > "$manifest_tmp"

if $smp6; then
    for script in sr6-console sr6-run sr6-preflight sr6-integrity sr6-net; do
        printf 'file /bin/%s %s/%s 755 0 0\n' "$script" "$initramfs_dir" "$script" >> "$manifest_tmp"
    done
fi

applets=(cat cttyhack dmesg ls mount ps setsid uname)
if [[ $profile == pfe-b4.6a || $profile == pfe-b4.6b || $profile == pfe-b4.6c || $profile == pfe-b4.7a || $profile == pfe-b4.7b || $profile == pfe-b4.7c || $profile == pfe-b4.7c.1 ]]; then
    applets+=(grep ifconfig ip reboot)
fi
if [[ $profile == pfe-b4.6b || $profile == pfe-b4.6c || $profile == pfe-b4.7a || $profile == pfe-b4.7b || $profile == pfe-b4.7c || $profile == pfe-b4.7c.1 ]]; then
    applets+=(ping sleep)
fi
if [[ $profile == pfe-b4.7c || $profile == pfe-b4.7c.1 ]]; then
    applets+=(ping6 udhcpc)
fi
for applet in "${applets[@]}"; do
    if ! grep -q "^slink /bin/$applet " "$manifest_tmp"; then
        printf 'slink /bin/%s busybox 777 0 0\n' "$applet" >> "$manifest_tmp"
    fi
done
if [[ $profile == pfe-b4.3 || $profile == pfe-b4.4 || $profile == pfe-b4.5a || $profile == pfe-b4.5b || $profile == pfe-b4.5b.1 || $profile == pfe-h1 || $profile == pfe-b4.6a || $profile == pfe-b4.6b || $profile == pfe-b4.6c || $profile == pfe-b4.7a || $profile == pfe-b4.7b || $profile == pfe-b4.7c || $profile == pfe-b4.7c.1 ]]; then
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
fi
if [[ $profile == pfe-b4.7a || $profile == pfe-b4.7b || $profile == pfe-b4.7c || $profile == pfe-b4.7c.1 ]]; then
    python3 "$dev_tools/stage-userspace.py" "${DS414J_DEB_CACHE:-$default_deb_cache}" \
        "$build_dir" >> "$manifest_tmp"
    if [[ $profile == pfe-b4.7c || $profile == pfe-b4.7c.1 ]]; then
        printf 'file /usr/sbin/lab-dhcp-event %s/lab-dhcp-event 755 0 0\n' \
            "$source_tree/tools/ds414j" >> "$manifest_tmp"
    fi
fi
if ! cmp -s "$manifest_tmp" "$manifest"; then
    mv -- "$manifest_tmp" "$manifest"
fi

kmake=(make -C "$source_tree" O="$build_dir" ARCH=arm
       CROSS_COMPILE="${CROSS_COMPILE:-arm-linux-gnueabihf-}" LOCALVERSION=)
"${kmake[@]}" ds414j_defconfig
"$source_tree/scripts/config" --file "$build_dir/.config" \
    --set-str INITRAMFS_SOURCE "$manifest"
if [[ -n $profile ]]; then
    "$source_tree/scripts/config" --file "$build_dir/.config" \
        --set-str LOCALVERSION "-ds414j-$profile"
fi
if [[ $profile == pfe-axi-reset-test || $profile == pfe-b4.1 ||
      $profile == pfe-b4.2 || $profile == pfe-b4.3 || $profile == pfe-b4.4 ||
      $profile == pfe-b4.5a || $profile == pfe-b4.5b ||
      $profile == pfe-b4.5b.1 || $profile == pfe-h1 || $profile == reboot-hold ]]; then
    "$source_tree/scripts/config" --file "$build_dir/.config" \
        --disable NET --disable COMCERTO_PFE_OBSERVE \
        --enable COMCERTO_PFE_AXI_RESET_TEST
elif [[ $profile == pfe-b4.6a || $profile == pfe-b4.6b || $profile == pfe-b4.6c || $profile == pfe-b4.7a || $profile == pfe-b4.7b || $profile == pfe-b4.7c || $profile == pfe-b4.7c.1 ]]; then
    "$source_tree/scripts/config" --file "$build_dir/.config" \
        --enable NET --enable INET --enable NETDEVICES --enable ETHERNET \
        --enable PHYLIB --enable OF_MDIO --enable REALTEK_PHY \
        --enable MFD_SYSCON --enable COMCERTO_PFE_AXI_RESET_TEST \
        --enable COMCERTO_PFE_HANDOFF_H1 --enable COMCERTO_PFE_B4_2 \
        --enable COMCERTO_PFE_B4_3 --enable COMCERTO_PFE_B4_4 \
        --enable COMCERTO_PFE_B4_5A --enable COMCERTO_PFE_B4_6A \
        --enable FW_LOADER --disable FW_LOADER_USER_HELPER \
        --disable MDIO_COMCERTO --disable COMCERTO_PFE_OBSERVE
fi
if [[ $profile == pfe-b4.6b || $profile == pfe-b4.6c || $profile == pfe-b4.7a || $profile == pfe-b4.7b || $profile == pfe-b4.7c || $profile == pfe-b4.7c.1 ]]; then
    "$source_tree/scripts/config" --file "$build_dir/.config" \
        --enable COMCERTO_PFE_B4_6B --disable IPV6
fi
if [[ $profile == pfe-b4.6c || $profile == pfe-b4.7a || $profile == pfe-b4.7b || $profile == pfe-b4.7c || $profile == pfe-b4.7c.1 ]]; then
    "$source_tree/scripts/config" --file "$build_dir/.config" --enable COMCERTO_PFE_B4_6C
fi
if [[ $profile == pfe-b4.7a || $profile == pfe-b4.7b || $profile == pfe-b4.7c || $profile == pfe-b4.7c.1 ]]; then
    "$source_tree/scripts/config" --file "$build_dir/.config" \
        --enable COMCERTO_PFE_B4_7A --enable UNIX98_PTYS --enable INET_DIAG \
        --enable INET_TCP_DIAG --enable INET_UDP_DIAG
fi
if [[ $profile == pfe-b4.7b || $profile == pfe-b4.7c || $profile == pfe-b4.7c.1 ]]; then
    "$source_tree/scripts/config" --file "$build_dir/.config" --enable COMCERTO_PFE_B4_7B
fi
if [[ $profile == pfe-b4.7c || $profile == pfe-b4.7c.1 ]]; then
    "$source_tree/scripts/config" --file "$build_dir/.config" \
        --enable COMCERTO_PFE_B4_7C --enable IPV6 --disable IPV6_SIT \
        --enable VLAN_8021Q --enable NET_CORE --enable MACVLAN
fi
if [[ $profile == pfe-b4.7c.1 ]]; then
    "$source_tree/scripts/config" --file "$build_dir/.config" \
        --enable COMCERTO_PFE_B4_7C_1 --enable EVENTFD
fi
if [[ $profile == pfe-b4.1 ]]; then
    "$source_tree/scripts/config" --file "$build_dir/.config" \
        --enable MFD_SYSCON --enable COMCERTO_PFE_HOLD --enable COMCERTO_PFE_B4_1
elif [[ $profile == reboot-hold ]]; then
    "$source_tree/scripts/config" --file "$build_dir/.config" \
        --enable MFD_SYSCON --enable COMCERTO_PFE_HOLD --disable COMCERTO_PFE_B4_1
elif [[ $profile == pfe-b4.2 ]]; then
    "$source_tree/scripts/config" --file "$build_dir/.config" \
        --enable COMCERTO_PFE_B4_2
elif [[ $profile == pfe-b4.3 || $profile == pfe-b4.4 || $profile == pfe-b4.5a || $profile == pfe-b4.5b || $profile == pfe-b4.5b.1 || $profile == pfe-h1 ]]; then
    "$source_tree/scripts/config" --file "$build_dir/.config" \
        --enable COMCERTO_PFE_B4_2 --enable COMCERTO_PFE_B4_3 \
        --enable FW_LOADER --disable FW_LOADER_USER_HELPER
    if [[ $profile == pfe-b4.4 || $profile == pfe-b4.5a || $profile == pfe-b4.5b || $profile == pfe-b4.5b.1 || $profile == pfe-h1 ]]; then
        "$source_tree/scripts/config" --file "$build_dir/.config" --enable COMCERTO_PFE_B4_4
    fi
    if [[ $profile == pfe-b4.5a || $profile == pfe-b4.5b || $profile == pfe-b4.5b.1 || $profile == pfe-h1 ]]; then
        "$source_tree/scripts/config" --file "$build_dir/.config" --enable COMCERTO_PFE_B4_5A
    fi
    if [[ $profile == pfe-b4.5b || $profile == pfe-b4.5b.1 || $profile == pfe-h1 ]]; then
        "$source_tree/scripts/config" --file "$build_dir/.config" --enable COMCERTO_PFE_B4_5B
    fi
    if [[ $profile == pfe-b4.5b.1 || $profile == pfe-h1 ]]; then
        "$source_tree/scripts/config" --file "$build_dir/.config" --enable COMCERTO_PFE_B4_5B_1
    fi
    if [[ $profile == pfe-h1 ]]; then
        "$source_tree/scripts/config" --file "$build_dir/.config" --enable COMCERTO_PFE_HANDOFF_H1
    fi
fi
if $h23; then
    "$source_tree/scripts/config" --file "$build_dir/.config" \
        --enable COMCERTO_PFE_H2_3
fi
if $smp2b; then
    "$source_tree/scripts/config" --file "$build_dir/.config" \
        --disable SMP --enable COMCERTO_DS414J_SMP2B
fi
if $smp3; then
    "$source_tree/scripts/config" --file "$build_dir/.config" \
        --enable SMP --set-val NR_CPUS 2 --disable HOTPLUG_CPU \
        --disable ARM_PSCI --disable CACHE_L2X0 --disable NEON \
        --enable COMCERTO_DS414J_SMP3 \
        --set-str LOCALVERSION "-ds414j-smp3"
fi
if $smp3 && { ! $smp6 || $smp_diag; }; then
    "$source_tree/scripts/config" --file "$build_dir/.config" --enable COMCERTO_DS414J_SMP2B
fi
if $smp4; then
    "$source_tree/scripts/config" --file "$build_dir/.config" \
        --enable COMCERTO_DS414J_SMP4 --disable ARM_LPAE \
        --set-val PANIC_TIMEOUT 0 --set-str LOCALVERSION "-ds414j-smp4"
fi
if $smp5; then
    "$source_tree/scripts/config" --file "$build_dir/.config" \
        --enable ARM_ERRATA_742230 --enable ARM_ERRATA_742231 \
        --enable ARM_ERRATA_743622 --enable ARM_ERRATA_751472 \
        --enable COMCERTO_DS414J_SMP5 --set-str LOCALVERSION "-ds414j-smp5"
fi
if $smp6; then
    "$source_tree/scripts/config" --file "$build_dir/.config" \
        --enable COMCERTO_DS414J_SMP6 --set-str LOCALVERSION "-ds414j-$2"
fi
if $no742230; then
    "$source_tree/scripts/config" --file "$build_dir/.config" \
        --disable ARM_ERRATA_742230 --enable COMCERTO_DS414J_NO742230
fi
"${kmake[@]}" olddefconfig
if $no742230 && { ! grep -qx 'CONFIG_COMCERTO_DS414J_NO742230=y' "$build_dir/.config" ||
                  ! grep -qx '# CONFIG_ARM_ERRATA_742230 is not set' "$build_dir/.config"; }; then
    echo "The 742230 comparison requires the experimental guard and an omitted workaround." >&2
    exit 1
fi
if $smp6 && ! grep -qx 'CONFIG_COMCERTO_DS414J_SMP6=y' "$build_dir/.config"; then
    echo "SMP6 requires the Copy HIF DMA mapping guard." >&2
    exit 1
fi
if $smp3 && { ! $smp6 || $smp_diag; } && ! grep -qx 'CONFIG_COMCERTO_DS414J_SMP2B=y' "$build_dir/.config"; then
    echo "Cannot enable the historical DS414j SMP probes." >&2
    exit 1
fi
if $smp5 && ! grep -qx 'CONFIG_COMCERTO_DS414J_SMP5=y' "$build_dir/.config"; then
    echo "Cannot enable the DS414j Cortex-A9 verified errata profile." >&2
    exit 1
fi
if $smp4 && ! grep -qx 'CONFIG_COMCERTO_DS414J_SMP4=y' "$build_dir/.config"; then
    echo "Cannot enable the DS414j secondary boot profile." >&2
    exit 1
fi
if $smp3; then
    for option in SMP COMCERTO_DS414J_SMP3 ARM_ERRATA_754322 ARM_ERRATA_764369; do
        if ! grep -qx "CONFIG_${option}=y" "$build_dir/.config"; then
            echo "SMP3 requires $option." >&2
            exit 1
        fi
    done
    if grep -Eq '^CONFIG_(HOTPLUG_CPU|ARM_PSCI|CACHE_L2X0|NEON)=y$' "$build_dir/.config"; then
        echo "SMP3 requires hotplug, PSCI, PL310 and NEON disabled." >&2
        exit 1
    fi
fi
if $smp2b && { ! grep -qx 'CONFIG_COMCERTO_DS414J_SMP2B=y' "$build_dir/.config" ||
               ! grep -qx '# CONFIG_SMP is not set' "$build_dir/.config"; }; then
    echo "SMP2b requires its observation hook and a UP kernel." >&2
    exit 1
fi
if $h23 && ! grep -qx 'CONFIG_COMCERTO_PFE_H2_3=y' "$build_dir/.config"; then
    echo "Cannot enable the DS414j H2.3 handover." >&2
    exit 1
fi
if ! grep -qx 'CONFIG_POWER_RESET_SYNOLOGY_DS414J=y' "$build_dir/.config"; then
    echo "Cannot enable the DS414j restart driver." >&2
    exit 1
fi
if [[ $profile == pfe-axi-reset-test ]] &&
    ! grep -qx 'CONFIG_COMCERTO_PFE_AXI_RESET_TEST=y' "$build_dir/.config"; then
    echo "Cannot enable the DS414j PFE AXI reset test configuration." >&2
    exit 1
fi
if [[ $profile == pfe-b4.1 ]] &&
    ! grep -qx 'CONFIG_COMCERTO_PFE_B4_1=y' "$build_dir/.config"; then
    echo "Cannot enable the DS414j PFE B4.1 configuration." >&2
    exit 1
fi
if [[ $profile == reboot-hold ]] &&
    ! grep -qx 'CONFIG_COMCERTO_PFE_HOLD=y' "$build_dir/.config"; then
    echo "Cannot enable DS414j PFE HOLD." >&2
    exit 1
fi
if [[ $profile == pfe-b4.2 ]] &&
    ! grep -qx 'CONFIG_COMCERTO_PFE_B4_2=y' "$build_dir/.config"; then
    echo "Cannot enable the DS414j PFE B4.2 configuration." >&2
    exit 1
fi
if [[ $profile == pfe-b4.3 ]] &&
    ! grep -qx 'CONFIG_COMCERTO_PFE_B4_3=y' "$build_dir/.config"; then
    echo "Cannot enable the DS414j PFE B4.3 configuration." >&2
    exit 1
fi
if [[ $profile == pfe-b4.4 ]] &&
    ! grep -qx 'CONFIG_COMCERTO_PFE_B4_4=y' "$build_dir/.config"; then
    echo "Cannot enable the DS414j PFE B4.4 configuration." >&2
    exit 1
fi
if [[ $profile == pfe-b4.5a ]] &&
    ! grep -qx 'CONFIG_COMCERTO_PFE_B4_5A=y' "$build_dir/.config"; then
    echo "Cannot enable the DS414j PFE B4.5a configuration." >&2
    exit 1
fi
if [[ $profile == pfe-b4.5b ]] &&
    ! grep -qx 'CONFIG_COMCERTO_PFE_B4_5B=y' "$build_dir/.config"; then
    echo "Cannot enable the DS414j PFE B4.5b configuration." >&2
    exit 1
fi
if [[ $profile == pfe-b4.5b.1 ]] &&
    ! grep -qx 'CONFIG_COMCERTO_PFE_B4_5B_1=y' "$build_dir/.config"; then
    echo "Cannot enable the DS414j PFE B4.5b.1 configuration." >&2
    exit 1
fi
if [[ $profile == pfe-h1 ]]; then
    for option in COMCERTO_PFE_HANDOFF_H1 COMCERTO_PFE_B4_5B_1; do
        if ! grep -qx "CONFIG_${option}=y" "$build_dir/.config"; then
            echo "Cannot enable the DS414j H1 option $option." >&2
            exit 1
        fi
    done
fi
if [[ $profile == pfe-b4.6a || $profile == pfe-b4.6b || $profile == pfe-b4.6c || $profile == pfe-b4.7a || $profile == pfe-b4.7b || $profile == pfe-b4.7c || $profile == pfe-b4.7c.1 ]]; then
    for option in NET INET COMCERTO_PFE_HANDOFF_H1 COMCERTO_PFE_B4_6A; do
        if ! grep -qx "CONFIG_${option}=y" "$build_dir/.config"; then
            echo "Cannot enable the DS414j B4.6a option $option." >&2
            exit 1
        fi
    done
fi
if [[ $profile == pfe-b4.6b || $profile == pfe-b4.6c || $profile == pfe-b4.7a || $profile == pfe-b4.7b || $profile == pfe-b4.7c || $profile == pfe-b4.7c.1 ]] && ! grep -qx 'CONFIG_COMCERTO_PFE_B4_6B=y' "$build_dir/.config"; then
    echo "Cannot enable the DS414j B4.6b datapath." >&2
    exit 1
fi
if [[ $profile == pfe-b4.6c || $profile == pfe-b4.7a || $profile == pfe-b4.7b || $profile == pfe-b4.7c || $profile == pfe-b4.7c.1 ]] && ! grep -qx 'CONFIG_COMCERTO_PFE_B4_6C=y' "$build_dir/.config"; then
    echo "Cannot enable the DS414j B4.6c IRQ/NAPI datapath." >&2
    exit 1
fi
if [[ $profile == pfe-b4.7a || $profile == pfe-b4.7b || $profile == pfe-b4.7c || $profile == pfe-b4.7c.1 ]]; then
    for option in COMCERTO_PFE_B4_7A UNIX98_PTYS INET_TCP_DIAG INET_UDP_DIAG; do
        if ! grep -qx "CONFIG_${option}=y" "$build_dir/.config"; then
            echo "Cannot enable the DS414j B4.7a option $option." >&2
            exit 1
        fi
    done
fi
if [[ $profile == pfe-b4.7b || $profile == pfe-b4.7c || $profile == pfe-b4.7c.1 ]] && ! grep -qx 'CONFIG_COMCERTO_PFE_B4_7B=y' "$build_dir/.config"; then
    echo "Cannot enable the DS414j B4.7b option COMCERTO_PFE_B4_7B." >&2
    exit 1
fi
if [[ $profile == pfe-b4.7c || $profile == pfe-b4.7c.1 ]]; then
    options=(COMCERTO_PFE_B4_7C IPV6 VLAN_8021Q MACVLAN)
    if [[ $profile == pfe-b4.7c.1 ]]; then
        options+=(COMCERTO_PFE_B4_7C_1 EVENTFD PACKET)
    fi
    for option in "${options[@]}"; do
        if ! grep -qx "CONFIG_${option}=y" "$build_dir/.config"; then
            echo "Cannot enable the DS414j $profile option $option." >&2
            exit 1
        fi
    done
fi
"${kmake[@]}" -j"${JOBS:-$(nproc)}" zImage "${dtb_targets[@]}"

# Stage at 0x10000000. Barebox copies the payload to 0x06000000 so the
# decompressor runs within the first 128 MiB.
make_uimage() {
    local dtb="$1" stem="$2" name="$3" payload="$4"

    local dtb_path="$boot_dir/dts/mindspeed/$dtb"
    local -a mac_bytes

    if [[ $profile == pfe-b4.6b || $profile == pfe-b4.6c || $profile == pfe-b4.7a || $profile == pfe-b4.7b || $profile == pfe-b4.7c || $profile == pfe-b4.7c.1 ]]; then
        cp -- "$dtb_path" "$build_dir/$stem.dtb"
        dtb_path="$build_dir/$stem.dtb"
        if [[ -n $mac ]]; then
            IFS=: read -r -a mac_bytes <<< "$mac"
            fdtput -t bx "$dtb_path" /pfe@9c000000/ethernet-port \
                local-mac-address "${mac_bytes[@]}"
        fi
    fi
    cat "$boot_dir/zImage" "$dtb_path" > "$payload"
    if (( $(stat -c %s -- "$payload") + 64 > staging_bytes )); then
        echo "The uImage exceeds the DS414j TFTP staging window ($staging_bytes bytes)." >&2
        exit 1
    fi

    local image="$build_dir/$stem.uImage" candidate="$build_dir/$stem.uImage.tmp"

    mkimage -A arm -O linux -T kernel -C none -a 0x06000000 -e 0x06000000 \
        -n "$name" -d "$payload" "$candidate"
    if [[ $profile == pfe-b4.7a || $profile == pfe-b4.7b || $profile == pfe-b4.7c || $profile == pfe-b4.7c.1 ]]; then
        python3 "$dev_tools/verify-uimage.py" "$candidate" "${mac:-00:00:00:00:00:00}" "$build_dir"
    elif [[ -n $mac ]]; then
        python3 "$dev_tools/verify-uimage.py" "$candidate" "$mac"
    fi
    mv -f -- "$candidate" "$image"
}

if [[ $profile == pfe-axi-reset-test ]]; then
    make_uimage "$control_dtb" ds414j-pfe-axi-reset-control \
        'Linux 7.3.5 DS414j AXI control' "$build_dir/ds414j-pfe-axi-reset-control-zImage-dtb"
    make_uimage "$dtb_name" "$image_stem" "$image_name" "$build_dir/$image_stem-zImage-dtb"
elif [[ $profile == pfe-b4.1 ]]; then
    make_uimage "$hold_dtb" ds414j-pfe-hold \
        'Linux 7.3.5 DS414j PFE HOLD' "$build_dir/ds414j-pfe-hold-zImage-dtb"
    make_uimage "$dtb_name" "$image_stem" "$image_name" "$build_dir/$image_stem-zImage-dtb"
elif [[ $profile == reboot-hold || $profile == pfe-b4.2 ||
        $profile == pfe-b4.3 || $profile == pfe-b4.4 || $profile == pfe-b4.5a || $profile == pfe-b4.5b || $profile == pfe-b4.5b.1 || $profile == pfe-h1 || $profile == pfe-b4.6a || $profile == pfe-b4.6b || $profile == pfe-b4.6c || $profile == pfe-b4.7a || $profile == pfe-b4.7b || $profile == pfe-b4.7c || $profile == pfe-b4.7c.1 ]]; then
    make_uimage "$dtb_name" "$image_stem" "$image_name" "$build_dir/$image_stem-zImage-dtb"
else
    make_uimage "$dtb_name" "$image_stem" "$image_name" "$build_dir/ds414j-zImage-dtb"
fi
