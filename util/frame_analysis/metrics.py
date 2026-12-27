"""Metrics with explicit scope. No API handles or replay state are cached across captures."""
import collections
import hashlib
import io
import itertools
import re
import struct
import subprocess
import tempfile
from pathlib import Path


def digest(blob):
    return hashlib.sha256(blob).hexdigest()


# Numeric IDs from the SPIR-V core and GLSL.std.450 grammars. Each body
# instruction contributes to one bucket. Wait is a compatibility field only:
# barriers, atomics and group synchronization cannot measure hardware stalls.
_CATEGORIES = ('aluFloat', 'aluInputInterpolation', 'aluComplex', 'aluBoolean',
               'aluHalf', 'aluInteger', 'memorySample', 'memoryStore', 'memoryLoad',
               'controlFlow', 'other', 'wait')
# Sampling and gathering use the sampler. Fetch, read and write are separate.
_SAMPLE = {*range(87, 95), 96, 97, *range(305, 313), 314, 315, 4480, 4481, 4545}
_LOAD = {61, 95, 98, 227, 274, 276, 313, 320, 4457, 5302, 5359, 5367,
         5577, 5580, 5946, 6231, 6232, 6233, 6258}
# Copies and read-modify-write atomics are counted once, by their write effect.
_STORE = {62, 63, 64, 99, *range(228, 243), 259, 275, 277,
          318, 319, 4458, 5303, 5360, 5368, 5578, 5581,
          5614, 5615, 5947, 6035, 6235, 6259}
# Separate the existing LS instruction count by SPIR-V address space. This is
# neither a byte count nor a prediction of off-chip traffic. In particular,
# Function/Private values may become registers, and UniformConstant includes
# descriptor loads. Keep texture sampling and interpolated inputs separate.
_MEMORY_KEYS = ('temporaryLoad', 'temporaryStore', 'resourceLoad', 'resourceStore',
                'otherLoad', 'otherStore')
# UniformConstant, Uniform, CrossWorkgroup, PushConstant, AtomicCounter, Image,
# StorageBuffer, TileImageEXT, TileAttachmentQCOM, ShaderRecordBufferKHR and
# PhysicalStorageBuffer. Workgroup, I/O, generic and unknown addresses are other.
_RESOURCE_STORAGE = {0, 2, 5, 9, 10, 11, 12, 4172, 4491, 5343, 5349}
_IMAGE_MEMORY = {95, 98, 99, 313, 320, 5577, 5578, 5580, 5581}
# Pointer-valued SSA results are identified by result *type*, including pointer
# parameters, access chains, casts, loads, phi and select. Only visit opcodes
# with an IdResultType / IdResult pair: literal operands can collide with IDs.
_POINTER_RESULTS = {1, 46, 52, 55, 57, 60, 61, 65, 66, 67, 70, 81, 83, 120, 121, 122,
                    123, 124, 169, 245, 400, 4419, 4420, 4423, 4424, 5119, 5126, 5398,
                    5601, 5818, 5934, 5938, 6244}
# SPIR-V operand word containing the effective pointer, including word 0
# (opcode/word count). Follow the same destination-only rule as _STORE.
_MEMORY_POINTER = dict.fromkeys((62, 63, 64, 228, 319, 4458, 5303, 5360, 5368, 6259), 1)
_MEMORY_POINTER.update(dict.fromkeys((61, 227, *range(229, 243), 318, 4457, 5302, 5359,
                                      5367, 5614, 5615, 6035, 6258), 3))
_MEMORY_POINTER.update({259: 4, 6231: 5, 6232: 5, 6233: 5, 6235: 6})
_TERMINATORS = {*range(249, 256), 4416, 4448, 4449, 5294, 5335, 5336}
_CONTROL = {57, 245, 246, 247, 5380} | _TERMINATORS
_BOOLEAN = {*range(154, 192), 261, 262, 316, *range(333, 337), 362, 363, 364}
_INTEGER = {109, 110, 113, 114, 118, 119, 126, 128, 130, 132, 134, 135, 137, 138,
            139, *range(149, 153), *range(194, 206), 264, 267, 268, 270, 271, 349,
            351, 353, 354, 356, 357, 359, 360, 361, *range(4450, 4456)}
_FLOAT = {111, 112, 115, 116, 127, 129, 131, 133, 136, *range(140, 149),
          *range(207, 216), 265, 266, 269, 350, 352, 355, 358}
_GLSL_INT = {5, 7, 38, 39, 41, 42, 44, 45, 47, 73, 74, 75}
_GLSL_FLOAT = {1, 2, 3, 4, 6, *range(8, 13), 35, 36, 37, 40, 43, 46, *range(48, 54),
               68, 70, 71, 79, 80, 81}
_GLSL_COMPLEX = {*range(13, 35), 66, 67, 69, 72}


def _memory_class(op, blob, pos, size, pointers):
    if op in _IMAGE_MEMORY:
        return 'resource'
    operand = _MEMORY_POINTER.get(op)
    if operand is not None and operand < size:
        storage = pointers.get(struct.unpack_from('<I', blob, pos + operand * 4)[0])
        if storage in (6, 7):  # Private / Function
            return 'temporary'
        if storage in _RESOURCE_STORAGE:
            return 'resource'
    # Pipes, missing IDs and unsupported address spaces stay visible.
    return 'other'


def _category(op, blob, pos, size, extensions, half_types, varying_pointers):
    if op in _SAMPLE:
        return 'memorySample'
    if op == 61 and size >= 4 and struct.unpack_from('<I', blob, pos + 12)[0] in varying_pointers:
        return 'aluInputInterpolation'
    if op in _LOAD:
        return 'memoryLoad'
    if op in _STORE:
        return 'memoryStore'
    if op in _CONTROL:
        return 'controlFlow'
    if op in _BOOLEAN:
        return 'aluBoolean'
    if op in _INTEGER:
        return 'aluInteger'
    if op in (12, 4433):  # OpExtInst / OpExtInstWithForwardRefsKHR
        if size < 5:
            raise ValueError('Truncated SPIR-V extended instruction')
        library, code = struct.unpack_from('<II', blob, pos + 12)
        name = extensions.get(library, '')
        # Unknown sets (including non-semantic debug records) still count as
        # body instructions, but their IDs are unrelated to GLSL opcodes.
        if name != 'GLSL.std.450':
            return 'other'
        if code in (76, 77, 78):
            return 'aluInputInterpolation'
        if code in _GLSL_COMPLEX:
            return 'aluComplex'
        if code in _GLSL_INT:
            return 'aluInteger'
        if code not in _GLSL_FLOAT:
            return 'other'
    elif op not in _FLOAT:
        return 'other'
    if size > 1 and struct.unpack_from('<I', blob, pos + 4)[0] in half_types:
        return 'aluHalf'
    return 'aluFloat'


def _disassemble(blob, compiler, instructions):
    """Join real spirv-dis output by byte offset, never by printed line number."""
    if not instructions:
        return []
    tools = (Path(compiler).resolve().parent if compiler else
             Path(__file__).resolve().parents[1]/'replaylab'/'tools')
    exe = tools/'spirv-dis.exe'
    try:
        if not exe.is_file():
            return []
        process = subprocess.run(
            [str(exe), '--raw-id', '--offsets', '--no-header', '--no-color', '--no-indent', '-'],
            input=bytes(blob), stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
            timeout=30, creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
    except (OSError, subprocess.TimeoutExpired):
        return []
    if process.returncode:
        return []
    # OpSource can span many lines. Publish only a complete, unambiguous join.
    for raw in io.BytesIO(process.stdout):
        text, _, offset = raw.rstrip().rpartition(b'; 0x')
        if not re.fullmatch(rb'[0-9a-fA-F]{8}', offset):
            continue
        row = instructions.get(int(offset, 16))
        if row is not None:
            text = text.strip()
            if 'text' in row or not re.match(rb'(?:%\d+ = )?Op\w+', text):
                return []
            row['text'] = text.decode('utf8', 'replace')
    if any('text' not in row for row in instructions.values()):
        return []
    return list(instructions.values())


def _counters(**fields):
    return dict(fields, count=0, categories=dict.fromkeys(_CATEGORIES, 0),
                memoryBreakdown=dict.fromkeys(_MEMORY_KEYS, 0))


def _peak(row, value):
    # Don't present a lower bound as a known peak when a second function also
    # maps to this line but its instruction set or CFG is unsupported.
    previous = row.get('pressurePeak', 0)
    if previous is None or value is None:
        row.update(pressurePeak=None, risk=0)
    elif value > previous or 'pressurePeak' not in row:
        # Fixed, GPU-independent navigation bands. Not spill thresholds.
        row.update(pressurePeak=value, risk=1 + (value >= 16) + (value >= 32))


# Core Shader opcodes with IdResultType, IdResult and then Id operands.
# Literal operands are explicitly excluded below. Treating every word as an
# ID would extend lifetimes for swizzles, branch weights and image masks.
_VALUE_OPS = {12, 55, 57, *range(59, 62), *range(65, 71), *range(77, 85),
              *range(86, 99), *range(100, 108), *range(109, 125), *range(126, 153),
              *range(154, 192), *range(194, 206), *range(207, 216), 227,
              *range(229, 243), 245, *range(261, 272), *range(305, 317), 318, 320,
              *range(333, 367), 400, 401, 402, 403, 4433, 5614, 5615, 6035}
_NO_VALUE_OPS = {62, 63, 64, 99, 218, 219, 220, 221, 224, 225, 228, 246, 247, 256, 257,
                 319, 5380} | _TERMINATORS
_ID_PREFIX = {59: 0, 61: 1, 62: 2, 63: 2, 64: 3, 68: 1, 79: 2, 81: 1, 82: 2, 123: 1,
              246: 0, 247: 0, 249: 0, 250: 1, 251: 1, 256: 0, 257: 0}
_IMAGE_MASK = dict.fromkeys((*range(87, 100), *range(305, 316), 320), 2)
_IMAGE_MASK.update(dict.fromkeys((89, 90, 93, 94, 96, 97, 99, 307, 308, 311, 312, 314, 315), 3))


class _Pressure:
    """Intraprocedural may-liveness, in numeric SPIR-V SSA values, not registers.

    Count a scalar, vector or matrix as one value. Ignore constants, addresses,
    handles and aggregates. Branch live-outs are a union; no dynamic frequency,
    scheduling, register packing, spill or caller/callee overlap is inferred.
    """
    def __init__(self, numeric_types, wide_ids, extensions):
        self.numeric_types = numeric_types
        self.wide_ids = wide_ids
        self.extensions = extensions
        self.values = set()
        self.blocks = {}
        self.label = None
        self.parents = collections.defaultdict(set)
        self.phis = collections.defaultdict(set)
        self.valid = True

    def label_start(self, label):
        if label in self.blocks or self.label is not None:
            self.valid = False
        self.label = label
        self.blocks[label] = []

    def record(self, op, args, rows):
        if self.label is None and op != 55:
            self.valid = False
        result = None
        if op in _VALUE_OPS and len(args) >= 2:
            typ, ident = args[:2]
            args = args[2:]
            if typ in self.numeric_types:
                result = ident
                self.values.add(ident)
                if self.numeric_types[typ] > 32:
                    self.wide_ids.add(ident)
        elif op not in _NO_VALUE_OPS:
            self.valid = False
        if op == 55:  # Numeric parameters are live-ins, outside the body.
            return
        if op == 245:  # Phi input uses belong to the incoming edges.
            if not args or len(args) % 2:
                self.valid = False
            for value, parent in zip(args[::2], args[1::2]):
                self.phis[parent].add(value)
            args = ()
        elif op in (12, 4433):
            library = self.extensions.get(args[0], '') if args else ''
            if library.startswith('NonSemantic.') or library == 'OpenCL.DebugInfo.100':
                args = ()
            elif library == 'GLSL.std.450':
                args = args[2:]  # Skip import and literal operation number.
            else:
                self.valid = False
        elif op in (249, 250, 251):
            if op == 249 and len(args) == 1:
                successors = args
            elif op == 250 and len(args) in (3, 5):
                successors = args[1:3]
            elif op == 251 and len(args) >= 2:
                stride = 3 if args[0] in self.wide_ids else 2
                if (len(args) - 2) % stride:
                    self.valid = False
                successors = args[1::stride]  # Default and case labels.
            else:
                self.valid = False
                successors = ()
            for successor in successors:
                self.parents[successor].add(self.label)
        elif op in _IMAGE_MASK:
            mask = _IMAGE_MASK[op]
            args = args[:mask] + args[mask + 1:]
        elif 264 <= op <= 271 or op == 342 or 349 <= op <= 364:
            args = args[2:]  # Scope and GroupOperation.
        if op in _ID_PREFIX:
            args = args[:_ID_PREFIX[op]]
        # Outside Phi, definitions dominate their uses. Restrict uses to real
        # numeric values produced inside this function, including parameters.
        uses = tuple(v for v in args if v in self.values)
        self.blocks.setdefault(self.label, []).append((result, uses, op == 245, rows))
        if op in _TERMINATORS:
            self.label = None

    def _live_out(self):
        if (not self.valid or self.label is not None or not self.blocks or
                not self.parents.keys() <= self.blocks.keys() or
                not self.phis.keys() <= self.blocks.keys()):
            return None
        out = {key: self.values.intersection(self.phis.get(key, ())) for key in self.blocks}
        pending = list(self.blocks)
        queued = set(pending)
        # Bound both repeated work on cycles and accumulated CFG state. Very
        # large or malformed inputs still get their original instruction stats.
        budget = max(100000, 32 * sum(map(len, self.blocks.values())))
        capacity = 1000000
        while pending:
            label = pending.pop()
            queued.remove(label)
            live = out[label].copy()
            budget -= len(self.blocks[label]) + len(live)
            if budget < 0:
                return None
            for result, uses, _, _ in reversed(self.blocks[label]):
                live.discard(result)
                live.update(uses)
            for parent in self.parents.get(label, ()):
                old_size = len(out[parent])
                out[parent].update(live)
                added = len(out[parent]) - old_size
                capacity -= added
                if capacity < 0:
                    return None
                if added and parent not in queued:
                    pending.append(parent)
                    queued.add(parent)
        return out

    def apply(self):
        out = self._live_out()
        for label, records in self.blocks.items():
            live = out[label] if out is not None else None
            phi_peak = 0
            for result, uses, phi, rows in reversed(records):
                peak = None
                if live is not None:
                    after = len(live)
                    live.discard(result)
                    live.update(uses)
                    peak = max(after, len(live))
                    if phi:  # Results of adjacent Phi nodes appear together.
                        phi_peak = peak = max(phi_peak, peak)
                for row in rows:
                    _peak(row, peak)


def spirv(blob, generated_glsl=False, stage='', detail=False, compiler=None):
    """Count all compiled functions, including those unreachable from a given entry.

    Inlined code belongs to its enclosing SPIR-V function. A location is a
    debug-info navigation hint, not a reconstruction of source function bounds.
    """
    if len(blob) < 20 or len(blob) % 4 or blob[:4] != b'\x03\x02#\x07':
        raise ValueError('Invalid SPIR-V header')
    pos, module, texture = 20, 0, 0
    function = None
    names, functions = {}, []
    block, blocks, instructions = None, [], {}
    location = None
    strings, extensions, half_types = {}, {}, set()
    numeric_types, wide_ids = {}, set()
    locations, flat_inputs, varying_pointers = set(), set(), set()
    categories = dict.fromkeys(_CATEGORIES, 0)
    memory = dict.fromkeys(_MEMORY_KEYS, 0)
    pointer_types, pointers = {}, {}
    lines = collections.defaultdict(_counters)
    while pos < len(blob):
        op, size = struct.unpack_from('<HH', blob, pos)
        end = pos + size * 4
        if not size or end > len(blob):
            raise ValueError('Malformed SPIR-V instruction at {}'.format(pos))
        # For GLSL, omit only debug records added by our own -g switch.
        # A captured SPIR-V module always retains its full instruction count.
        if not generated_glsl or op not in (2, 7, 8, 317):
            module += 1
        if 20 <= op <= 24 and size >= 2:  # Bool, integer, float, vector, matrix
            ident = struct.unpack_from('<I', blob, pos + 4)[0]
            # Only the integer selector width affects OpSwitch literal sizes.
            numeric_types[ident] = (struct.unpack_from('<I', blob, pos + 8)[0]
                                    if op == 21 and size >= 3 else 0)
        elif 41 <= op <= 52 and size >= 3:  # Constants are never live temporaries.
            typ, ident = struct.unpack_from('<II', blob, pos + 4)
            if numeric_types.get(typ, 0) > 32:
                wide_ids.add(ident)
        if op in (32, 39, 4417) and size >= 3:  # TypePointer / ForwardPointer / UntypedPointer
            ident, storage = struct.unpack_from('<II', blob, pos + 4)
            pointer_types[ident] = storage
        elif op in (59, 4418) and size >= 4:  # Variable / UntypedVariable
            ident, storage = struct.unpack_from('<II', blob, pos + 8)
            pointers[ident] = storage
        elif pointer_types and op in _POINTER_RESULTS and size >= 3:
            type_id, ident = struct.unpack_from('<II', blob, pos + 4)
            if type_id in pointer_types:
                pointers[ident] = pointer_types[type_id]
        if op in (5, 7, 11):  # OpName / OpString / OpExtInstImport
            if size < 3:
                raise ValueError('Truncated SPIR-V string')
            ident = struct.unpack_from('<I', blob, pos + 4)[0]
            text, nul, _ = bytes(blob[pos + 8:end]).partition(b'\0')
            if not nul:
                raise ValueError('Unterminated SPIR-V string')
            table = names if op == 5 else strings if op == 7 else extensions
            table[ident] = text.decode('utf8', 'replace')
        elif op == 8:  # OpLine (file id, line, column)
            if size != 4:
                raise ValueError('Malformed SPIR-V OpLine')
            file_id, line = struct.unpack_from('<II', blob, pos + 4)
            filename = strings.get(file_id)
            location = (filename, line) if filename and line else None
        elif op == 317:  # OpNoLine
            if size != 1:
                raise ValueError('Malformed SPIR-V OpNoLine')
            location = None
        elif op in (22, 23, 24) and size >= 3:
            # Only an actual OpTypeFloat 16 or its vector/matrix constitutes
            # half arithmetic. RelaxedPrecision and 16-bit integers do not.
            ident, component = struct.unpack_from('<II', blob, pos + 4)
            if (component == 16 if op == 22 else component in half_types):
                half_types.add(ident)
        elif op == 71 and size >= 3 and stage == 'frag':
            target, decoration = struct.unpack_from('<II', blob, pos + 4)
            if decoration == 30 and size >= 4:  # Location
                locations.add(target)
            elif decoration == 14:  # Flat
                flat_inputs.add(target)
        elif op == 59 and size >= 4 and function is None:  # OpVariable Input
            # Non-flat fragment varyings are a static interpolation proxy.
            # Builtins and vertex attributes remain ordinary loads.
            ident, storage = struct.unpack_from('<II', blob, pos + 8)
            if storage == 1 and ident in locations and ident not in flat_inputs:
                varying_pointers.add(ident)
        elif op == 54:  # OpFunction
            if size != 5:
                raise ValueError('Malformed SPIR-V OpFunction')
            if function is not None:
                raise ValueError('Nested SPIR-V function')
            function_id = struct.unpack_from('<I', blob, pos + 8)[0]
            function_location = location
            function = _counters(name=names.get(function_id) or '%{}'.format(function_id))
            pressure = _Pressure(numeric_types, wide_ids, extensions)
        elif op == 55 and function is not None:  # OpFunctionParameter
            pressure.record(op, struct.unpack_from('<{}I'.format(size - 1), blob, pos + 4), ())
        elif op == 248 and function is not None:  # OpLabel
            if size != 2:
                raise ValueError('Malformed SPIR-V OpLabel')
            label = struct.unpack_from('<I', blob, pos + 4)[0]
            pressure.label_start(label)
            if detail:
                block = _counters(name='%{}'.format(label), file='', line=0,
                                  function=len(functions))
        elif op == 56:  # OpFunctionEnd
            if size != 1 or function is None:
                raise ValueError('Malformed SPIR-V OpFunctionEnd')
            if function['count']:  # Skip declarations without a body.
                file, line = function_location or ('', 0)
                function.update(file=file, line=line)
                pressure.apply()
                functions.append(function)
            function = pressure = None
            block = None
            location = None
        elif function is not None and op != 0:  # Nop
            if varying_pointers and op in (65, 66, 67, 70, 83) and size >= 4:
                # Access chains and copies can propagate a varying pointer.
                result, base = struct.unpack_from('<II', blob, pos + 8)
                if base in varying_pointers:
                    varying_pointers.add(result)
            category = _category(op, blob, pos, size, extensions, half_types, varying_pointers)
            texture += int(87 <= op <= 99)  # Preserve this literal opcode range.
            categories[category] += 1
            access = None
            if category in ('memoryLoad', 'memoryStore'):
                kind = _memory_class(op, blob, pos, size, pointers)
                access = kind + ('Load' if category == 'memoryLoad' else 'Store')
                memory[access] += 1
            rows = [function]
            if location:
                if function_location is None:
                    function_location = location
                rows.append(lines[location])
            if detail:
                file, line = location or ('', 0)
                if block is not None:
                    if not block['count']:
                        blocks.append(block)
                    rows.append(block)
                    if line and not block['line']:
                        block.update(file=file, line=line)
                instructions[pos] = dict(category=category, file=file, line=line,
                                         function=len(functions),
                                         block=len(blocks) - 1 if block is not None else -1)
                if access:
                    instructions[pos]['memoryClass'] = access
            for row in rows:
                row['count'] += 1
                row['categories'][category] += 1
                if access:
                    row['memoryBreakdown'][access] += 1
            if detail:
                rows.append(instructions[pos])
            args = struct.unpack_from('<{}I'.format(size - 1), blob, pos + 4)
            pressure.record(op, args, rows)
            if op in _TERMINATORS:
                location = None
                block = None
        pos = end
    if function is not None:
        raise ValueError('Unclosed SPIR-V function')
    body = sum(categories.values())
    mapped = [dict(row, file=file, line=line) for (file, line), row in sorted(lines.items())]
    result = dict(moduleOps=module, functionOps=body, imageOps87to99=texture,
                  instructionCategories=categories, instructionCategoryTotal=body,
                  memoryBreakdown=memory,
                  instructionLines=mapped, instructionFunctions=functions)
    for function in functions:
        _peak(result, function['pressurePeak'])
    if not functions:
        _peak(result, None)
    if detail:
        result.update(instructionBlocks=blocks, instructionAsm=_disassemble(blob, compiler, instructions))
    return result


def spirv_details(blob, stage, compiler):
    return spirv(blob, stage=stage, detail=True, compiler=compiler)


def instruction_count(blob, stage, encoding, compiler, unity_gles=False, detail=False):
    if blob[:4] == b'\x03\x02#\x07':
        return dict(source='SPIR-V', **spirv(blob, stage=stage, detail=detail, compiler=compiler))
    if encoding != 'GLSL' or not compiler.is_file():
        return {'unavailable': encoding}
    # Never resolve includes from a capture against local user files.
    if re.search(rb'#\s*include|GL_GOOGLE_include_directive', blob):
        return {'unavailable': 'GLSL include'}
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / ('input.' + stage)
        src.write_bytes(blob.rstrip(b'\0'))
        out = Path(tmp) / 'module.spv'
        # Keep the generated GLSL filename stable for OpString / OpLine.
        cmd = [str(compiler), '-G', '-g', '--auto-map-bindings', '--auto-map-locations',
               '-o', str(out), src.name]
        source = 'GLSL → glslang -G SPIR-V'
        if unity_gles and re.search(rb'(?m)^\s*#version\s+300\s+es\b', blob):
            # glslang requires ES 3.1 to produce SPIR-V. This option applies
            # only to instruction counting. MOC receives Unity's original GLSL.
            cmd[1:1] = ['--glsl-version', '310es']
            source = 'GLSL ES 300 → glslang 310es -G SPIR-V'
        p = subprocess.run(cmd, cwd=tmp, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           timeout=30, creationflags=0x08000000)
        if p.returncode or not out.exists():
            return {'unavailable': p.stdout.decode('utf8', 'replace')[:500]}
        return dict(source=source, **spirv(out.read_bytes(), generated_glsl=True, stage=stage,
                                           detail=detail, compiler=compiler))


def defines(src):
    return sorted(set(re.findall(r'^\s*#\s*define\s+([A-Za-z_]\w*(?:[ \t]+[\w.+-]+)?)',
                                 src, re.M)))


def variant_groups(source, limit=256):
    """Count explicit Unity pragma groups by program. Excludes engine-generated permutations."""
    source = re.sub(r'/\*.*?\*/|//[^\n]*', '', source.replace('\\\n', ''), flags=re.S)
    shared = '\n'.join(re.findall(r'\b(?:HLSL|CG)INCLUDE\b(.*?)\bEND(?:HLSL|CG)\b', source, re.S))
    programs = re.findall(r'\b(?:HLSL|CG)PROGRAM\b(.*?)\bEND(?:HLSL|CG)\b', source, re.S) or [source]
    result = []
    for program in programs:
        groups, skip, ignored = [], set(), []
        for pragma in re.findall(r'^\s*#\s*pragma\s+([^\n]+)', shared + '\n' + program, re.M):
            fields = pragma.split()
            if not fields:
                continue
            name, options = fields[0], fields[1:]
            if name == 'skip_variants':
                skip.update(options)
            elif re.fullmatch(r'(multi_compile|shader_feature)(?:_local)?(?:_(vertex|fragment|hull|domain|geometry|raytracing))?', name) and options:
                if name.startswith('shader_feature') and len(options) == 1:
                    options.insert(0, '_')
                groups.append((name, list(dict.fromkeys('_' if not s.strip('_') else s for s in options))))
            elif name.startswith(('multi_compile', 'shader_feature')):
                ignored.append(pragma)
        n = 1
        choices = []
        for name, options in groups:
            choices.append([v for v in options if v not in skip])
            n *= len(choices[-1])
        examples = [' '.join(sorted(set(c) - {'_'})) or '∅'
                    for c in itertools.islice(itertools.product(*choices), limit)]
        result.append(dict(groups=groups, skipped=sorted(skip), excluded=ignored, count=str(n),
                           combinations=examples, truncated=n > limit))
    return result


def statistics(frame):
    draws = frame['events']
    valid = [d for d in draws if d.get('gpuMs') is not None]
    total = sum(d['gpuMs'] for d in valid)
    variants, passes = {}, {}
    for d in draws:
        d['gpuPercent'] = 100 * d['gpuMs'] / total if total and d.get('gpuMs') is not None else None
        combo = '|'.join(k + ':' + v for k, v in sorted(d['shaders'].items()))
        d['combo'] = combo
        for group, key in [(passes, d['pass']), (variants, combo)]:
            if not key:
                continue
            row = group.setdefault(key, dict(events=0, measured=0, gpuMs=None, gpuPercent=None))
            row['events'] += 1
            if d['gpuPercent'] is not None:
                row['measured'] += 1
                for metric in ['gpuMs', 'gpuPercent']:
                    row[metric] = (row[metric] or 0) + d[metric]
    frame.update(combinations=variants, passes=passes, measured=len(valid), gpuMs=total or None)


def align(base, cur):
    # Order is only used within a pass. Prefer unique exact shader+geometry keys.
    def key(e):
        # A quality tier can swap URP renderers. Keep the camera and pass names and flag
        # the changed parent path in the result, even when draw geometry is identical.
        path = re.sub(r'(?<= / )ScriptableRenderer\.Execute: [^/]+ / ', '', e['pass'])
        return (path, e['kind'])
    def detail(e):
        return key(e) + (e['combo'], e['indices'], e['instances'], e['topology'])
    a = base['events']
    b = cur['events']
    left, right = collections.Counter(map(detail, a)), collections.Counter(map(detail, b))
    matches = {detail(e): i for i, e in enumerate(b)
               if e['combo'] and left[detail(e)] == right[detail(e)] == 1}
    rest = collections.defaultdict(collections.deque)
    for i, e in enumerate(b):
        if detail(e) not in matches:
            rest[key(e)].append(i)
    used = set()
    for e in a:
        j = matches.get(detail(e))
        how = 'pass+shader+geometry'
        if j is None and rest[key(e)]:
            j, how = rest[key(e)].popleft(), 'pass+order'
        if j is None:
            yield e, None, 'removed'
        else:
            used.add(j)
            if e['pass'] != b[j]['pass']:
                how += ' (renderer changed)'
            yield e, b[j], how
    for j, e in enumerate(b):
        if j not in used:
            yield None, e, 'added'


def compare(a, b):
    rows = []
    for old, new, mode in align(a, b):
        item = dict(a=old and old['eid'], b=new and new['eid'], match=mode,
                    label=(new or old)['pass'], changes={})
        if old and new:
            for field in ['pass','combo', 'indices', 'instances', 'topology', 'outputs', 'dispatch']:
                if old.get(field) != new.get(field):
                    item['changes'][field] = [old.get(field), new.get(field)]
            for field in ['parameters', 'textures']:
                l, r = old[field], new[field]
                for name in sorted(set(l) | set(r)):
                    if l.get(name) != r.get(name):
                        item['changes'][field + '.' + name] = [l.get(name), r.get(name)]
            if old.get('gpuMs') is not None and new.get('gpuMs') is not None:
                item['deltaMs'] = new['gpuMs'] - old['gpuMs']
        rows.append(item)
    return rows
