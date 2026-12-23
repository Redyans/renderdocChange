"""Checks for Unity binary decoding without an installed editor or GPU."""
import struct
import sys
import unittest
from pathlib import Path
from tempfile import TemporaryDirectory
from unittest.mock import call, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import unity_binary


def module(stage, name=b"main"):
    return struct.pack("<5IHHII8s", 0x07230203, 0x10000, 0, 4, 0, 15, 5, stage, 1, name)


def bundle(*modules):
    return b"UnityFS\0" + b"".join(struct.pack("<I", len(m)) + m for m in modules)


def graphics(*modules):
    header = bytearray(176)
    header[3] = 2
    body = bytearray()
    for index, data in reversed(list(enumerate(modules))):
        struct.pack_into("<II", header, index * 8 + 4, len(header) + len(body), len(data))
        body.extend(data)
    return header + body


class UnityBinaryTests(unittest.TestCase):
    def unpack(self, source, backend="Vulkan", kernel=""):
        with TemporaryDirectory() as folder:
            path = Path(folder) / "shader.bin"
            path.write_bytes(source)
            return unity_binary.unpack(path, backend, kernel=kernel)

    def test_gles_split_and_nested_directives(self):
        source = b"""#version 300 es
#define COMMON 1
#ifdef VERTEX
#if ENABLE
#ifdef VERTEX
in vec3 p;
#endif
#else
in vec4 p;
#endif
void main() { gl_Position = p; }
#endif
#if defined(FRAGMENT)
out vec4 c;
void main() { c = vec4(1.0); }
#endif
"""
        rows = self.unpack(source, "GLES3")
        self.assertEqual([r[0] for r in rows], ["vert", "frag"])
        self.assertTrue(all(r[1] == "main" and r[3] == "GLSL" for r in rows))
        self.assertTrue(all(r[2].startswith(b"#version 300 es\n#define COMMON") for r in rows))
        self.assertIn(b"#if ENABLE\n#ifdef VERTEX", rows[0][2])
        self.assertNotIn(b"out vec4 c", rows[0][2])
        self.assertNotIn(b"gl_Position", rows[1][2])
        self.assertNotIn(b"#if defined(FRAGMENT)", rows[1][2])

    def test_gles_per_stage_version_with_trailing_nul(self):
        row, = self.unpack(b"#ifdef FRAGMENT\n#version 310 es\nvoid main(){}\n#endif\n\0", "GLES3")
        self.assertEqual(row[2], b"#version 310 es\nvoid main(){}\n")

    def test_gles_bad_sections(self):
        for source in (b"#ifdef VERTEX\nvoid main(){}\n", b"#endif\n", b"void main(){}\n",
                       b"#ifdef VERTEX\n#if X\nvoid main(){}\n#endif",
                       b"#ifdef FRAGMENT\n#endif", b"#ifdef VERTEX\nvoid main(){}\n#endif\n#endif"):
            with self.subTest(source=source), self.assertRaises(ValueError):
                self.unpack(source, "GLES3")

    def test_vulkan_header_unaligned_packed_modules(self):
        # Match real Unity offsets 176/430. A magic string inside one payload
        # must not create a new stage or truncate the compressed data.
        vert = b"LOMS" + b"v" * 672
        frag = b"LOMS" + b"f" * 246 + b"LOMS"
        with patch.object(unity_binary, "_decode_smol", side_effect=[module(0), module(4)]) as decode:
            rows = self.unpack(graphics(vert, frag))
        self.assertEqual(decode.call_args_list, [call(vert, None), call(frag, None)])
        self.assertEqual(rows, (("vert", "main", module(0), "SPIRV"),
                                ("frag", "main", module(4), "SPIRV")))

    def test_vulkan_bad_ranges(self):
        for offset, size in ((177, 40), (0, 1), (216, 41), (0xffffffff, 24), (16, 40)):
            data = graphics(module(0), module(4))
            struct.pack_into("<II", data, 4, offset, size)
            with self.subTest(offset=offset), self.assertRaises(ValueError):
                self.unpack(data)

    def test_malformed_smol_output_size(self):
        for size in (0, 23, 0x80000000):
            with self.subTest(size=size), self.assertRaises(ValueError):
                self.unpack(graphics(b"LOMS" + bytes(16) + struct.pack("<I", size)))

    def test_raw_spirv(self):
        self.assertEqual(self.unpack(module(4)), (("frag", "main", module(4), "SPIRV"),))

    def test_compute_uncompressed_bundle(self):
        self.assertEqual(self.unpack(bundle(module(5)) + b"trailer", kernel="CSMain"),
                         (("comp", "main", module(5), "SPIRV"),))
        named = module(5, b"CSMain")
        self.assertEqual(self.unpack(bundle(named), kernel="CSMain"),
                         (("comp", "CSMain", named, "SPIRV"),))

    def test_invalid_compute_bundles(self):
        program = module(5)
        for bad in (bundle(), bundle(program)[:-1], bundle(module(4)), bundle(program, program),
                    bundle(program + module(5)[20:]), bundle(module(5, b"Other")),
                    bundle(program + bytes(4)), bundle(program + bytes(1)),
                    bundle(program[:20]), bundle() + program, program):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                self.unpack(bad, kernel="CSMain")
        with self.assertRaises(ValueError):
            self.unpack(bundle(program), "GLES3", kernel="CSMain")


if __name__ == "__main__":
    unittest.main()
