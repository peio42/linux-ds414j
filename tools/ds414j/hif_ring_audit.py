#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Inspect offline DS414j HIF Copy ring captures under the QNAP layout."""

import argparse
from dataclasses import dataclass, fields
from itertools import combinations
from pathlib import Path
import re
import struct
import sys

COUNT = 64
STRIDE = 16
RING_SIZE = COUNT * STRIDE
SLOT_SIZE = 2048
ADDR_LIMIT = 1 << 32
OWN = 1 << 31
DIR = 1 << 20
LAST = 1 << 19
LIFM = 1 << 18
RINGS = {"RX": 0x03E80000, "TX": 0x03E80400}
QNAP_POOLS = {"RX": 0x03E40000, "TX": 0x03E60000}
WORD = r"(?:0x)?([0-9a-f]{8})"
DUMP_ROW = re.compile(
    rf"{WORD}:" + (rf"[ \t]+{WORD}" * 4) + r"(?:[ \t]{2,}.{0,16})?",
    re.IGNORECASE,
)


@dataclass(frozen=True)
class Span:
    name: str
    start: int
    end: int

    def overlaps(self, other):
        return self.start < other.end and other.start < self.end

    def __str__(self):
        return f"{self.name} [0x{self.start:08x},0x{self.end:08x})"


RESERVED = (
    Span("MSP/PFE", 0x02C00000, 0x04000000),
    Span("CLASS", 0x04000000, 0x04400000),
)
CLASS_TABLE = RESERVED[1]


@dataclass(frozen=True)
class Descriptor:
    ctrl: int
    status: int
    data: int
    next: int

    @property
    def length(self):
        return self.ctrl & 0xffff

    @property
    def owned(self):
        return bool(self.ctrl & OWN)

    def buffer_span(self, name):
        return Span(name, self.data, self.data + max(SLOT_SIZE, self.length))

    def describe(self):
        flags = ",".join(name for mask, name in (
            (OWN, "OWN"), (DIR, "DIR"), (LAST, "LAST"), (LIFM, "LIFM")
        ) if self.ctrl & mask)
        return (f"ctrl=0x{self.ctrl:08x} status=0x{self.status:08x} "
                f"len={self.length} flags={flags or '-'} "
                f"data=0x{self.data:08x} next=0x{self.next:08x}")


def read_text_ring(text, base):
    result = []
    for line_number, line in enumerate(text.splitlines(), 1):
        if not line.strip():
            continue
        match = DUMP_ROW.fullmatch(line.strip())
        if not match:
            raise ValueError(f"line {line_number}: expected address and four 32-bit hex words")
        address, *words = (int(word, 16) for word in match.groups())
        expected = base + len(result) * STRIDE
        if len(result) == COUNT or address != expected:
            raise ValueError(f"line {line_number}: unexpected address 0x{address:08x}; "
                             f"expected 0x{expected:08x} within the ring")
        result.append(Descriptor(*words))
    if len(result) != COUNT:
        raise ValueError(f"{len(result)} rows, expected {COUNT}")
    return result


def read_ring(path, base, binary_endian):
    try:
        if path.suffix.lower() in (".bin", ".raw"):
            with path.open("rb") as capture:
                data = capture.read(RING_SIZE + 1)
            if len(data) != RING_SIZE:
                raise ValueError(f"expected exactly {RING_SIZE} raw bytes")
            layout = struct.Struct("<4I" if binary_endian == "little" else ">4I")
            return [Descriptor(*words) for words in layout.iter_unpack(data)]
        with path.open(encoding="ascii") as capture:
            data = capture.read(8193)
        if len(data) > 8192:
            raise ValueError("text ring exceeds 8192 characters; extract only its dump rows")
        return read_text_ring(data, base)
    except (OSError, ValueError) as exc:
        raise ValueError(f"{path}: {exc}") from exc


def outside_reserved(span):
    """Yield uncovered parts, accounting for the adjacent reservations."""
    cursor = span.start
    for region in RESERVED:
        if cursor >= span.end or region.end <= cursor:
            continue
        if cursor < region.start:
            yield cursor, min(span.end, region.start)
        cursor = max(cursor, region.end)
    if cursor < span.end:
        yield cursor, span.end


def check_span(span, issues):
    if span.end > ADDR_LIMIT:
        issues.append(f"{span}: 32-bit address overflow")
    for start, end in outside_reserved(span):
        issues.append(f"{span.name}: outside reservations [0x{start:08x},0x{end:08x})")


def inspect_chain(direction, descriptors, issues):
    base = RINGS[direction]
    nodes = {}
    for index, desc in enumerate(descriptors):
        address = base + index * STRIDE
        if base <= desc.next < base + RING_SIZE and (desc.next - base) % STRIDE == 0:
            nodes[address] = desc.next
        else:
            issues.append(f"{direction}[{index:02d}]: next 0x{desc.next:08x} "
                          "is not an aligned descriptor in this ring")
            check_span(Span(f"{direction}[{index:02d}] next target", desc.next,
                            desc.next + STRIDE), issues)

    current = base
    visited = set()
    while current in nodes and current not in visited:
        visited.add(current)
        current = nodes[current]
    if len(visited) != COUNT or current != base:
        issues.append(f"{direction}: captured next chain from BDP does not form one "
                      f"{COUNT}-node cycle (visited {len(visited)}, stopped at 0x{current:08x})")


def inspect_capture(rings, extra_regions=()):
    issues = []
    buffers = []
    occupied = [Span(f"{direction} descriptors", base, base + RING_SIZE)
                for direction, base in RINGS.items()]
    for ring in occupied:
        check_span(ring, issues)
        for region in (CLASS_TABLE, *extra_regions):
            if ring.overlaps(region):
                issues.append(f"{ring} overlaps {region}")
    occupied.extend((CLASS_TABLE, *extra_regions))
    for direction, descriptors in rings.items():
        inspect_chain(direction, descriptors, issues)
        for index, desc in enumerate(descriptors):
            name = f"{direction}[{index:02d}]"
            if desc.owned and (not desc.length or bool(desc.ctrl & DIR) != (direction == "RX")):
                issues.append(f"{name}: OWN with unexpected length or direction ({desc.describe()})")
            if desc.length > SLOT_SIZE:
                issues.append(f"{name}: captured len={desc.length} exceeds QNAP slot {SLOT_SIZE}")
            if not desc.data:
                issues.append(f"{name}: zero data address (QNAP slots retain a data pointer)")
                if desc.owned or desc.length:
                    check_span(desc.buffer_span(name), issues)
                continue

            span = desc.buffer_span(name)
            check_span(span, issues)
            buffers.append(span)
            for region in occupied:
                if span.overlaps(region):
                    issues.append(f"{span} overlaps {region}")

    for first, second in combinations(buffers, 2):
        if first.overlaps(second):
            issues.append(f"{first} overlaps {second}")
    return issues


def buffer_coverage(descriptors):
    spans = sorted((desc.buffer_span("") for desc in descriptors if desc.data),
                   key=lambda span: span.start)
    merged = []
    for span in spans:
        if merged and span.start <= merged[-1][1]:
            start, end = merged[-1]
            merged[-1] = (start, max(end, span.end))
        else:
            merged.append((span.start, span.end))
    return merged


def report_capture(label, rings, extra_regions, verbose):
    print(f"{label}: sample only; cache visibility, consistency and DMA drain unverified")
    for direction, descriptors in rings.items():
        qnap_slots = sum(desc.data == QNAP_POOLS[direction] + index * SLOT_SIZE
                         for index, desc in enumerate(descriptors))
        print(f"  {direction}: BDP=0x{RINGS[direction]:08x}, "
              f"OWN={sum(d.owned for d in descriptors)}/{COUNT}, "
              f"len={min(d.length for d in descriptors)}..{max(d.length for d in descriptors)}, "
              f"QNAP slot matches={qnap_slots}/{COUNT}")
        for start, end in buffer_coverage(descriptors):
            print(f"    buffer coverage [0x{start:08x},0x{end:08x})")
        if verbose:
            for index, desc in enumerate(descriptors):
                span = f" {desc.buffer_span('envelope')}" if desc.data else ""
                print(f"    {direction}[{index:02d}] {desc.describe()}{span}")

    issues = inspect_capture(rings, extra_regions)
    if not issues:
        print("  Captured values fit the checked HIF Copy geometry and reservations.")
    for issue in issues:
        print(f"  CHECK {issue}")
    return bool(issues)


def report_changes(before, after):
    old_label, old_rings = before
    new_label, new_rings = after
    print(f"{old_label} -> {new_label}: differences in captured words")
    for direction in RINGS:
        count = 0
        for index, (old, new) in enumerate(zip(old_rings[direction], new_rings[direction])):
            changes = []
            for field in fields(Descriptor):
                first, second = getattr(old, field.name), getattr(new, field.name)
                if first != second:
                    changes.append(f"{field.name} 0x{first:08x}->0x{second:08x}")
            if changes:
                count += 1
                print(f"  {direction}[{index:02d}] " + ", ".join(changes))
        print(f"  {direction}: {count}/{COUNT} descriptors differ")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--capture", action="append", nargs=3, required=True,
                        metavar=("LABEL", "RX", "TX"),
                        help="one pair of .bin/.raw or text md -l files; repeat to compare")
    parser.add_argument("--binary-endian", choices=("little", "big"), default="little")
    parser.add_argument("--occupied", action="append", nargs=3, default=[],
                        metavar=("NAME", "START", "END"),
                        help="extra occupied physical interval, end exclusive; repeat as needed")
    parser.add_argument("--verbose", action="store_true", help="print every captured descriptor")
    args = parser.parse_args()
    try:
        regions = [Span(name, int(start, 0), int(end, 0)) for name, start, end in args.occupied]
        for region in regions:
            if not 0 <= region.start < region.end <= ADDR_LIMIT:
                raise ValueError(f"{region}: invalid occupied interval")
        captures = [
            (label, {direction: read_ring(Path(path), RINGS[direction], args.binary_endian)
                     for direction, path in zip(RINGS, (rx, tx))})
            for label, rx, tx in args.capture
        ]
    except ValueError as exc:
        parser.error(str(exc))

    print(f"QNAP model: {RING_SIZE} bytes per ring; per-buffer envelope "
          f"max(captured length, {SLOT_SIZE} bytes); DDR addresses treated as ARM physical.")
    failed = False
    for label, rings in captures:
        failed |= report_capture(label, rings, regions, args.verbose)
    for before, after in zip(captures, captures[1:]):
        report_changes(before, after)
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
