"""Checks for offline Vulkan entry point parsing without a GPU."""
import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from vk_static import entry_points


class StaticShaderTests(unittest.TestCase):
    header = struct.pack('<5I', 0x07230203, 0x10000, 0, 10, 0)

    def test_multiple_entries_and_interface_ids(self):
        vert = struct.pack('<HHII4sI', 15, 5, 0, 1, b'vs\0\0', 6)
        frag = struct.pack('<HHII8s', 15, 5, 4, 2, b'main\0')
        self.assertEqual(list(entry_points(self.header + vert + frag)),
                         [('vert', 'vs'), ('frag', 'main')])

    def test_invalid_instruction_or_missing_name(self):
        for op in (struct.pack('<HH', 15, 0), struct.pack('<HH', 15, 6),
                   struct.pack('<HHII4s', 15, 4, 4, 1, b'main')):
            with self.assertRaises(ValueError):
                list(entry_points(self.header + op))


if __name__ == '__main__':
    unittest.main()
