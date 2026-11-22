#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Validate the audited DSM PFE set and print its proposed load operations."""

import argparse
from dataclasses import dataclass
from hashlib import sha256
from pathlib import Path
from struct import Struct

ELF_HEADER = Struct(">16sHHIIIIIHHHHHH")
SECTION_HEADER = Struct(">10I")
PROGBITS, STRTAB, NOBITS = 1, 3, 8
ALLOC, EXEC = 2, 4
VERSION = b"pfe_10_00_5\x00"

# These are PE link addresses. Only the DDR addresses are also ARM addresses.
WINDOWS = {
    "class": (
        ("DMEM", 0, 0x2000),
        ("PMEM", 0x10000, 0x18000),
        ("DDR", 0x03FB0000, 0x03FB0360),
        ("PE-LMEM", 0xC3010000, 0xC3011900),
    ),
    "tmu": (("DMEM", 0, 0x800), ("PMEM", 0x10000, 0x12000)),
    "util": (
        ("DMEM", 0, 0x2000),
        ("DDR", 0x03F80000, 0x03F8A090),
        ("LMEM", 0xC0308000, 0xC030A400),
    ),
}

SHARED = {
    "class": {".dmem_sh": ("DMEM", 0x1140), ".pe_lmem_sh": ("PE-LMEM", 0x1900)},
    "tmu": {".dmem_sh": ("DMEM", 0x338)},
    "util": {".dmem_sh": ("DMEM", 0x5E1), ".ddr_sh": ("DDR", 0xCC0)},
}

# Pin the exact set matched to pfe.ko. A common .version alone does not pin ABI.
DIGESTS = {
    "class_c2000.elf": "357df6c80e5c20a653736f6fd4f30c4e082f5275ba6ac9bbdf813f03108c5304",
    "tmu_c2000.elf": "833321b98b43faf795df183d90e80f44425e2b252a48b7a3f936b2650c9d8a75",
    "util_c2000.elf": "bbc475353037ccb193b731ee67c086dde5f3ed9a1d3ba90b2dadc1520ef24fde",
    "util_c2000_revA0.elf": "a325a9d954a8e43cf26e6800d86ed56f53e1bb38c9be1bc4bfa29d60c5bb816b",
}


@dataclass(frozen=True)
class Section:
    kind: int
    flags: int
    addr: int
    offset: int
    size: int
    alignment: int


def require(ok, message):
    if not ok:
        raise ValueError(message)


def file_region(data, offset, size):
    require(offset <= len(data) and size <= len(data) - offset,
            f"file range 0x{offset:x}+0x{size:x} is out of bounds")
    return data[offset:offset + size]


def read_sections(data):
    (ident, kind, machine, version, entry, phoff, shoff, flags, ehsize,
     phsize, phnum, shsize, shnum, stridx) = ELF_HEADER.unpack(
        file_region(data, 0, ELF_HEADER.size)
    )
    require(ident[:7] == b"\x7fELF\x01\x02\x01", "expected ELF32 big-endian")
    require((kind, machine, version, flags) == (2, 0x6F, 1, 0x40005),
            "unexpected ELF type, architecture, version or flags")
    require(ehsize == ELF_HEADER.size and phsize == 32 and phnum > 0
            and phoff >= ehsize and not phoff % 4, "invalid ELF program table")
    file_region(data, phoff, phsize * phnum)
    require(shsize == SECTION_HEADER.size and 0 < stridx < shnum
            and shoff >= ehsize and not shoff % 4, "invalid ELF section table")
    table = list(SECTION_HEADER.iter_unpack(file_region(data, shoff, shnum * shsize)))
    require(not any(table[0]), "invalid null section")
    _, strtype, strflags, _, stroff, strlen, *_ = table[stridx]
    require(strtype == STRTAB and not strflags & ALLOC, "invalid section name table")
    names = file_region(data, stroff, strlen)
    require(names[:1] == names[-1:] == b"\x00", "unterminated section name table")

    sections = {}
    for nameoff, kind, flags, addr, offset, size, _, _, alignment, _ in table[1:]:
        end = names.find(b"\x00", nameoff)
        require(end > nameoff, "invalid section name offset")
        name = names[nameoff:end].decode("ascii")
        require(name not in sections, f"duplicate section {name}")
        require(not alignment or not alignment & (alignment - 1),
                f"invalid alignment for {name}")
        if kind != NOBITS:
            file_region(data, offset, size)
        sections[name] = Section(kind, flags, addr, offset, size, alignment)
    return entry, sections


def load_regions(engine, entry, sections):
    operations = {}
    for name, section in sections.items():
        if not section.flags & ALLOC:
            continue

        require(section.size > 0 and section.kind in (PROGBITS, NOBITS),
                f"unsupported allocated section {name}")
        address = section.addr
        end = address + section.size
        region = next((region for region, lo, hi in WINDOWS[engine]
                       if lo <= address < end <= hi), None)
        require(region is not None, f"{name} outside {engine} destinations")
        require(not address % max(1, section.alignment), f"misaligned address for {name}")
        executable = bool(section.flags & EXEC)
        if executable:
            require(section.kind == PROGBITS and region in ("PMEM", "DDR")
                    and not (address | section.offset | section.size) & 1,
                    f"invalid executable section {name}")
        else:
            require(region != "PMEM" and not address % 4, f"invalid data address for {name}")
        if section.kind == PROGBITS:
            require(address % 4 == section.offset % 4, f"misaligned data source for {name}")

        for other_name, (other_region, other) in operations.items():
            require(region != other_region or end <= other.addr
                    or other.addr + other.size <= address,
                    f"overlapping destinations {other_name} and {name}")
        operations[name] = (region, section)

    require(any(section.flags & EXEC and section.addr <= entry < section.addr + section.size
                for _, section in operations.values()), "entry point outside executable sections")
    for name, (region, size) in SHARED[engine].items():
        require(name in operations, f"missing DSM shared section {name}")
        actual_region, section = operations[name]
        require((actual_region, section.kind, section.size) == (region, PROGBITS, size),
                f"incompatible DSM shared section {name}")

    return operations


def read_plan(path, engine):
    try:
        with path.open("rb") as firmware:
            data = firmware.read(64 * 1024 + 1)
        require(len(data) <= 64 * 1024, "image exceeds audited size limit")
        entry, sections = read_sections(data)
        version = sections.get(".version")
        require(version and version.kind == PROGBITS and not version.flags & ALLOC
                and file_region(data, version.offset, version.size) == VERSION,
                "missing or incompatible DSM .version")
        operations = load_regions(engine, entry, sections)
        require(sha256(data).hexdigest() == DIGESTS[path.name],
                "SHA-256 differs from the audited DSM image")
        return entry, operations
    except (OSError, ValueError) as error:
        raise ValueError(f"{path.name}: {error}") from error


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, help="local DSM firmware directory")
    parser.add_argument("--device-id", required=True, type=lambda value: int(value, 0),
                        help="DEVICE_ID word from UART, e.g. 0x...")
    args = parser.parse_args()
    if not 0 < args.device_id < 0xffffffff:
        parser.error("DEVICE_ID must be a valid 32-bit register value")

    rev = (args.device_id >> 24) & 0xF
    util = "util_c2000.elf" if rev else "util_c2000_revA0.elf"
    names = {"class": "class_c2000.elf", "tmu": "tmu_c2000.elf", "util": util}
    try:
        plans = {engine: read_plan(args.directory / name, engine)
                 for engine, name in names.items()}
    except ValueError as error:
        parser.exit(1, f"{error}\n")

    print(f"DSM pfe_10_00_5, SoC revision {rev}, offline plan")
    for engine, (entry, operations) in plans.items():
        print(f"{engine.upper()} {names[engine]} entry=0x{entry:08x}")
        for name, (region, section) in operations.items():
            if region == "LMEM":
                action = "hold zero-fill"
            elif section.kind == NOBITS:
                action = "zero"
            else:
                action = f"copy file+0x{section.offset:x}"
            annotation = " shared" if name in SHARED[engine] else ""
            print(f"  {region:7} [0x{section.addr:08x}, 0x{section.addr + section.size:08x})"
                  f" {action:17} {name}{annotation}")


if __name__ == "__main__":
    main()
