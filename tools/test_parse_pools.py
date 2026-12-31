"""Synthetic camera IPC slots. No device dump is required."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest


def parse(count, length=0x1000):
    data = bytearray(0x16000 + 0x1000)
    struct.pack_into("<I", data, 0x16004, 0x116)
    struct.pack_into("<H", data, 0x1600c, count)
    with tempfile.TemporaryDirectory() as folder:
        src = Path(folder) / "ipc.bin"
        src.write_bytes(data[:0x16000 + length])
        return subprocess.run([sys.executable, Path(__file__).with_name("parse-pools.py"), src],
                              capture_output=True, text=True)


class PoolTests(unittest.TestCase):
    def test_last_descriptor_fits(self):
        result = parse(63)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(len(result.stdout.splitlines()), 65)

    def test_count_cannot_borrow_the_next_command_header(self):
        result = parse(64)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("slot 0", result.stderr)
        self.assertNotIn("0x00", result.stdout)

    def test_short_header_and_short_descriptor(self):
        for length in (7, 13, 31):
            with self.subTest(length=length):
                result = parse(1, length)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("truncated", result.stderr)
                self.assertNotIn("Traceback", result.stderr)


if __name__ == "__main__":
    unittest.main()
