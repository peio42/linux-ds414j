#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only

from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib

LOAD = 0x06000000
STAGE = 0x10000000
DEV_WINDOW = 0x01000000
PFE_RANGES = ((0x02c00000, 0x04000000), (0x04000000, 0x04400000))
ETHERNET = "/pfe@9c000000/ethernet-port"


def require(condition, problem):
    if not condition:
        raise ValueError(problem)


def property_value(dtb, node, prop, kind):
    return subprocess.check_output(
        ("fdtget", "-t", kind, dtb, node, prop), text=True).split()


def validate_layout(build, dtb, payload_bytes, zimage_bytes):
    symbols = {}
    for line in (build / "System.map").read_text().splitlines():
        address, _, name = line.split(maxsplit=2)
        if name in ("_text", "_end", "__initramfs_start"):
            symbols[name] = int(address, 16)
    offsets = {}
    for line in (build / ".config").read_text().splitlines():
        if line.startswith(("CONFIG_PAGE_OFFSET=", "CONFIG_PHYS_OFFSET=")):
            name, value = line.split("=", 1)
            offsets[name] = int(value, 16)
    delta = offsets["CONFIG_PHYS_OFFSET"] - offsets["CONFIG_PAGE_OFFSET"]
    kernel_start = symbols["_text"] + delta
    kernel_end = symbols["_end"] + delta
    ramfs_start = symbols["__initramfs_start"] + delta
    ramfs_end = ramfs_start + (build / "usr/initramfs_data.cpio").stat().st_size
    ram_base, ram_size = (int(x, 16) for x in property_value(dtb, "/memory@0", "reg", "x"))

    for node, span in zip(("firmware@2c00000", "pfe-class@4000000"), PFE_RANGES):
        res = f"/reserved-memory/{node}"
        start, length = (int(x, 16) for x in property_value(dtb, res, "reg", "x"))
        require((start, start + length) == span, f"unexpected range {res}")
        require(not property_value(dtb, res, "no-map", "x"), f"no-map missing on {res}")
    require(ram_base == 0 and ram_size >= STAGE + DEV_WINDOW, "staging outside DDR")
    require(kernel_start == 0x8000 and kernel_start < ramfs_start < ramfs_end <= kernel_end
            <= PFE_RANGES[0][0], "kernel/initramfs outside low DDR before PFE")
    require(PFE_RANGES[-1][1] <= LOAD and LOAD + DEV_WINDOW < 0x08000000 < STAGE,
            "zImage staging layout overlaps")
    require(payload_bytes + 64 <= DEV_WINDOW, "staging window exceeded")
    print(f"DDR kernel [0x{kernel_start:08x},0x{kernel_end:08x}), "
          f"initramfs [0x{ramfs_start:08x},0x{ramfs_end:08x}), "
          f"load [0x{LOAD:08x},0x{LOAD+payload_bytes:08x}), "
          f"DTB at 0x{LOAD+zimage_bytes:08x}, "
          f"TFTP [0x{STAGE:08x},0x{STAGE+payload_bytes+64:08x})")


def verify(image, mac, build):
    body = image.read_bytes()
    header, payload = body[:64], body[64:]
    magic, hdr_crc, _, size, load, entry, crc = struct.unpack_from(">7I", header)
    require((magic, load, entry) == (0x27051956, LOAD, LOAD)
            and header[28:32] == bytes((5, 2, 2, 0)), "bad uImage header")
    require(zlib.crc32(header[:4] + bytes(4) + header[8:]) == hdr_crc, "header CRC mismatch")
    require(size == len(payload) and zlib.crc32(payload) == crc, "payload size or CRC mismatch")
    zmagic, start, end = struct.unpack_from("<3I", payload, 0x24)
    require(zmagic == 0x016f2818 and 0 <= start < end and end - start < size, "bad zImage header")
    require((end - start) % 8 == 0, "appended DTB must be eight-byte aligned")
    fdt = payload[end - start:]
    require(struct.unpack_from(">2I", fdt) == (0xd00dfeed, len(fdt)), "bad appended DTB")
    with tempfile.NamedTemporaryFile(suffix=".dtb") as dtb:
        dtb.write(fdt)
        dtb.flush()
        values = property_value(dtb.name, ETHERNET, "local-mac-address", "bx")
        mac_bytes = bytes(int(x, 16) for x in values)
        require(mac_bytes == bytes.fromhex(mac.replace(":", "")), "appended DTB MAC mismatch")
        if build:
            validate_layout(build, dtb.name, size, end - start)
    print(f"Verified final uImage DTB MAC {mac_bytes.hex(':')}, payload {size} bytes")


if __name__ == "__main__":
    try:
        verify(Path(sys.argv[1]), sys.argv[2], Path(sys.argv[3]) if len(sys.argv) == 4 else None)
    except (ValueError, OSError, struct.error, subprocess.CalledProcessError) as error:
        sys.exit(f"uImage verification failed: {error}")
