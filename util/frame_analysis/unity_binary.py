"""Unpack programs emitted by BreadUnityCompiler for Android offline analysis."""
import os
import re
import struct
import subprocess
import tempfile
from pathlib import Path

from vk_static import entry_points

SPIRV_MAGIC = b"\x03\x02#\x07"
SMOL_MAGIC = b"LOMS"
_MAX_INPUT = 128 * 1024 * 1024
_MAX_MODULE = 64 * 1024 * 1024


def _entries(blob):
    if len(blob) < 20 or len(blob) > _MAX_MODULE:
        raise ValueError("Invalid SPIR-V size")
    version, _, bound, reserved = struct.unpack_from("<4I", blob, 4)
    if version not in range(0x10000, 0x10700, 0x100) or not bound or reserved:
        raise ValueError("Invalid SPIR-V header")
    # entry_points also checks the bounds of every SPIR-V instruction.
    entries = list(entry_points(blob))
    if not entries or any(stage is None for stage, _ in entries):
        raise ValueError("Missing or unsupported SPIR-V entry point")
    return entries


def _compute(bundle, kernel):
    # The batch compiler emits one uncompressed bundle per kernel/keyword set.
    # A serialized byte[] in Unity 2022.3 has a little-endian byte count. Only
    # accept one complete, unambiguous compute program, never the whole asset.
    selected = None
    cursor = 8
    while True:
        offset = bundle.find(SPIRV_MAGIC, cursor)
        if offset < 0:
            break
        cursor = offset + 4
        size = struct.unpack_from("<I", bundle, offset - 4)[0]
        if not (20 <= size <= _MAX_MODULE) or size % 4 or offset + size > len(bundle):
            continue
        program = bundle[offset:offset + size]
        entries = _entries(program)
        if selected is not None or len(entries) != 1 or entries[0][0] != "comp":
            raise ValueError("Expected exactly one compute entry in the Unity bundle")
        name = entries[0][1]
        if name != "main" and name != kernel:
            raise ValueError("SPIR-V entry does not match the requested Unity kernel")
        selected = ("comp", name, program, "SPIRV")
        cursor = offset + size
    if selected is None:
        raise ValueError("No length-prefixed Vulkan compute program found in Unity bundle")
    return selected


def _graphics_modules(blob):
    # Unity 2022.3 Vulkan v2 header. Each pair stores byte offset and byte
    # count, and the payloads can occur in reverse order without alignment.
    if len(blob) < 176 or blob[3] != 2:
        raise ValueError("Unsupported Unity Vulkan ShaderData header")
    ranges = []
    for slot in range(6):
        offset, size = struct.unpack_from("<II", blob, 4 + slot * 8)
        if not offset and not size:
            continue
        end = offset + size
        if offset < 176 or not 20 <= size <= _MAX_MODULE or end > len(blob):
            raise ValueError("Invalid Unity Vulkan module range")
        if any(offset < hi and lo < end for lo, hi in ranges):
            raise ValueError("Overlapping Unity Vulkan modules")
        ranges.append((offset, end))
    if not ranges:
        raise ValueError("Unity Vulkan ShaderData has no modules")
    for lo, hi in ranges:
        yield blob[lo:hi]


def _decode_smol(payload, helper):
    if len(payload) < 24:
        raise ValueError("Truncated SMOL-V header")
    size = struct.unpack_from("<I", payload, 20)[0]
    if not 20 <= size <= _MAX_MODULE or size % 4:
        raise ValueError("Invalid SMOL-V decoded size")
    if not helper or not Path(helper).is_file():
        raise FileNotFoundError("BreadSmolv.exe is required for Unity Vulkan ShaderData")
    with tempfile.TemporaryDirectory(prefix="bread-smolv-") as directory:
        source = Path(directory) / "input.smolv"
        target = Path(directory) / "output.spv"
        source.write_bytes(payload)
        run = subprocess.run([str(helper), str(source), str(target)],
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                             creationflags=0x08000000 if os.name == 'nt' else 0,
                             timeout=30)
        if run.returncode or not target.is_file() or target.stat().st_size != size:
            raise ValueError("SMOL-V decoding failed (exit {})".format(run.returncode))
        return target.read_bytes()


def _vulkan(blob, helper):
    if blob.startswith((SPIRV_MAGIC, SMOL_MAGIC)):
        modules = (blob,)
    else:
        modules = _graphics_modules(blob)
    for payload in modules:
        if payload.startswith(SMOL_MAGIC):
            payload = _decode_smol(payload, helper)
        for stage, name in _entries(payload):
            yield stage, name, payload, "SPIRV"


_STAGE = re.compile(r"#\s*(?:ifdef\s+|if\s+(?:defined\s*(?:\(\s*)?)?)(VERTEX|FRAGMENT)\s*\)?\s*$")
_DIRECTIVE = re.compile(r"#\s*(if|ifdef|ifndef|endif|elif|else)\b")


def _glsl(blob):
    source = blob.rstrip(b"\x00").decode("utf-8-sig")
    if "\x00" in source:
        raise ValueError("Unexpected binary data in Unity GLES program")
    # Only the top-level stage wrappers are removed. Common code belongs to
    # both outputs, including the version directive when Unity emits it once.
    clean = re.sub(r"/\*.*?\*/|//[^\n]*", lambda m: " " + "\n" * m.group().count("\n"),
                   source, flags=re.S)
    outputs = {"VERTEX": [], "FRAGMENT": []}
    active = None
    seen = set()
    depth = 0
    for line, directive in zip(source.split("\n"), clean.split("\n")):
        directive = directive.strip()
        match = _DIRECTIVE.match(directive)
        if match:
            keyword = match.group(1)
            if keyword in ("if", "ifdef", "ifndef"):
                marker = _STAGE.fullmatch(directive) if depth == 0 else None
                depth += 1
                if marker:
                    active = marker.group(1)
                    seen.add(active)
                    continue
            elif not depth:
                raise ValueError("Unbalanced GLSL preprocessor section")
            elif keyword == "endif":
                depth -= 1
                if depth == 0 and active:
                    active = None
                    continue
            elif depth == 1 and active:
                raise ValueError("Unsupported Unity GLSL stage branch")
        if active:
            outputs[active].append(line)
        else:
            for lines in outputs.values():
                lines.append(line)
    if depth:
        raise ValueError("Unbalanced GLSL preprocessor section")
    if not seen:
        raise ValueError("No VERTEX/FRAGMENT sections in Unity GLES program")
    for name, stage in (("VERTEX", "vert"), ("FRAGMENT", "frag")):
        if name in seen:
            text = "\n".join(outputs[name]).strip() + "\n"
            if not re.search(r"\bvoid\s+main\s*\(", text):
                raise ValueError("Missing main in Unity GLSL " + stage)
            yield stage, "main", text.encode("utf-8"), "GLSL"


def unpack(path, backend, helper=None, kernel=""):
    """Return (stage, entry, payload bytes, encoding) records for one compiler output."""
    with Path(path).open("rb") as stream:
        blob = stream.read(_MAX_INPUT + 1)
    if len(blob) > _MAX_INPUT:
        raise ValueError("Unity compiler output exceeds 128 MiB")
    if blob.startswith(b"UnityFS\x00"):
        if backend.upper() != "VULKAN":
            raise ValueError("Unity compute bundle extraction requires Vulkan")
        return (_compute(blob, kernel),)
    if kernel:
        raise ValueError("Expected a UnityFS compute bundle")
    if backend.upper() == "VULKAN":
        return tuple(_vulkan(blob, helper))
    if backend.upper() in ("GLES3", "GLES", "OPENGL ES", "OPENGLES"):
        return tuple(_glsl(blob))
    raise ValueError("Unsupported Unity shader backend: {}".format(backend))
