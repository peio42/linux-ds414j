# SPDX-License-Identifier: GPL-2.0-only
"""Synthetic HIF captures for the offline DS414j analyzer."""

from dataclasses import astuple, replace
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

import hif_ring_audit as audit


def capture():
    return {
        direction: [
            audit.Descriptor(
                audit.OWN | audit.DIR | audit.LIFM | audit.SLOT_SIZE if direction == "RX" else 0,
                0,
                pool + index * audit.SLOT_SIZE,
                base + (index + 1) % audit.COUNT * audit.STRIDE,
            )
            for index in range(audit.COUNT)
        ]
        for direction, base, pool in [
            ("RX", audit.RINGS["RX"], 0x03E40000),
            ("TX", audit.RINGS["TX"], 0x03E60000),
        ]
    }


def text_ring(ring, base):
    rows = []
    for index, desc in enumerate(ring):
        address = base + index * audit.STRIDE
        words = " ".join(f"{word:08x}" for word in astuple(desc))
        rows.append(f"{address:08x}: {words}                ................")
    return "\r\n".join(rows) + "\r\n"


class RingAuditTest(unittest.TestCase):
    def setUp(self):
        self.rings = capture()

    def set_descriptor(self, direction, index, **changes):
        desc = self.rings[direction][index]
        self.rings[direction][index] = replace(desc, **changes)

    def findings(self, *extra_regions):
        return "\n".join(audit.inspect_capture(self.rings, extra_regions))

    def test_normal_geometry_and_reserved_boundary(self):
        self.assertEqual(self.findings(), "")
        self.assertEqual(audit.buffer_coverage(self.rings["RX"]), [(0x03E40000, 0x03E60000)])
        self.assertEqual(list(audit.outside_reserved(
            audit.Span("crossing", 0x03FFFFF0, 0x04000010))), [])
        self.assertEqual(list(audit.outside_reserved(
            audit.Span("crossing", 0x043FFFF0, 0x04400010))),
            [(0x04400000, 0x04400010)])

    def test_short_cycle_and_cross_ring_pointer(self):
        self.set_descriptor("RX", 0, next=audit.RINGS["RX"])
        self.set_descriptor("TX", 63, next=audit.RINGS["RX"])
        result = self.findings()
        self.assertIn("visited 1", result)
        self.assertIn("not an aligned descriptor in this ring", result)

    def test_invalid_next_near_end_of_reservation(self):
        self.set_descriptor("TX", 12, next=0x043FFFF8)
        self.assertIn("next target: outside reservations [0x04400000,0x04400008)",
                      self.findings())

    def test_oversize_wrong_direction_and_zero(self):
        self.set_descriptor("TX", 0, ctrl=audit.OWN | audit.DIR | 3000, data=0)
        result = self.findings()
        self.assertIn("OWN with unexpected", result)
        self.assertIn("exceeds QNAP slot", result)
        self.assertIn("zero data address", result)
        self.assertIn("outside reservations", result)

    def test_unowned_buffer_envelope_and_overflow(self):
        self.set_descriptor("TX", 1, data=0x043FFFF0)
        self.set_descriptor("TX", 2, data=0xFFFFFFF0)
        result = self.findings()
        self.assertIn("TX[01]: outside reservations [0x04400000", result)
        self.assertIn("TX[02] [0xfffffff0,0x1000007f0): 32-bit address overflow", result)

    def test_buffer_overlaps_including_extra_occupied_range(self):
        self.set_descriptor("RX", 1, data=self.rings["TX"][0].data)
        self.set_descriptor("RX", 2, data=audit.RINGS["TX"])
        region = audit.Span("BMU2", 0x03E40000, 0x03E40800)
        result = self.findings(region)
        self.assertIn("overlaps TX[00]", result)
        self.assertIn("overlaps TX descriptors", result)
        self.assertIn("overlaps BMU2", result)

    def test_barebox_md_text_rejects_bad_rows(self):
        base = audit.RINGS["RX"]
        text = text_ring(self.rings["RX"], base)
        self.assertEqual(audit.read_text_ring(text, base), self.rings["RX"])
        with self.assertRaisesRegex(ValueError, "63 rows"):
            audit.read_text_ring("\n".join(text.splitlines()[:-1]), base)
        with self.assertRaisesRegex(ValueError, "unexpected address"):
            audit.read_text_ring(text.replace(f"{base+16:08x}:", f"{base:08x}:", 1), base)
        with self.assertRaisesRegex(ValueError, "four 32-bit"):
            audit.read_text_ring(text.replace("80140800", "invalid!", 1), base)

    def test_binary_and_text_cli_comparison(self):
        with tempfile.TemporaryDirectory() as directory:
            directory = Path(directory)
            rx = directory / "rx.bin"
            tx = directory / "tx.txt"
            tx2 = directory / "tx2.raw"
            rx.write_bytes(b"".join(struct.pack("<4I", *astuple(d)) for d in self.rings["RX"]))
            tx.write_text(text_ring(self.rings["TX"], audit.RINGS["TX"]))
            self.set_descriptor("TX", 0, status=0xf0, ctrl=audit.OWN | audit.LIFM | 88)
            tx2.write_bytes(b"".join(struct.pack("<4I", *astuple(d)) for d in self.rings["TX"]))
            cli = [sys.executable, audit.__file__, "--capture", "first", rx, tx,
                   "--capture", "second", rx, tx2]
            result = subprocess.run(cli, capture_output=True, text=True, check=True)
            self.assertIn("cache visibility, consistency and DMA drain unverified", result.stdout)
            self.assertIn("ctrl 0x00000000->0x80040058", result.stdout)
            self.assertIn("status 0x00000000->0x000000f0", result.stdout)
            self.assertIn("TX: 1/64 descriptors differ", result.stdout)

            tx2.write_bytes(bytes(1023))
            result = subprocess.run(cli, capture_output=True, text=True)
            self.assertEqual(result.returncode, 2)
            self.assertIn("expected exactly 1024 raw bytes", result.stderr)

    def test_big_endian_binary_and_geometry_exit_code(self):
        with tempfile.TemporaryDirectory() as directory:
            directory = Path(directory)
            paths = [directory / f"{direction}.bin" for direction in audit.RINGS]
            self.set_descriptor("RX", 1, data=0x04400000)
            for direction, path in zip(audit.RINGS, paths):
                path.write_bytes(b"".join(struct.pack(">4I", *astuple(d))
                                          for d in self.rings[direction]))

            cli = [sys.executable, audit.__file__, "--binary-endian", "big",
                   "--capture", "sample", *paths]
            result = subprocess.run(cli, capture_output=True, text=True)
            self.assertEqual(result.returncode, 1)
            self.assertIn("RX[01]: outside reservations", result.stdout)
            self.assertIn("QNAP slot matches=63/64", result.stdout)
            self.assertIn("buffer coverage [0x04400000,0x04400800)", result.stdout)


if __name__ == "__main__":
    unittest.main()
