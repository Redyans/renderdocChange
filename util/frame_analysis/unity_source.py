"""Recompile a selected Unity pass as debug SPIR-V, without running the editor."""
import os
import re
import struct
import subprocess
import tempfile
from pathlib import Path

import metrics
import source_functions
import unity_stage


_STAGES = {'vert': ('vertex', 'vs'), 'frag': ('fragment', 'ps'), 'comp': ('compute', 'cs')}
_IDENT = r'[A-Za-z_][A-Za-z_0-9]*'
_BLOCK = re.compile(r'\b(HLSL|CG)(INCLUDE|PROGRAM)\b(.*?)\b(?:ENDHLSL|ENDCG)\b', re.I | re.S)
_PRAGMA = re.compile(r'(?m)^[ \t]*#[ \t]*pragma[ \t]+(\w+)[ \t]*([^\n]*)')
_INCLUDE = re.compile(r'(?m)^[ \t]*#[ \t]*(include(?:_with_pragmas)?)[ \t]*[<"]([^>"\n]+)[>"][ \t]*$')


def _clean(text):
    # Keep character offsets and line numbers when ignoring commented-out Pass blocks.
    return re.sub(r'"(?:\\.|[^"\\])*"|//[^\n]*|/\*.*?\*/',
                  lambda m: m[0] if m[0].startswith('"') else re.sub(r'[^\n]', ' ', m[0]),
                  text, flags=re.S)


class _Input:
    def __init__(self, job, overrides=None):
        self.overrides = overrides or {}
        self.required_paths = set(self.overrides)
        self.source = Path(job['source']).resolve()
        self.host = Path(job['host']).resolve() if job.get('host') else self.source
        project = (Path(job['project']).resolve() if job.get('project')
                   else unity_stage.project_of(self.host))
        if project and not (project/'Assets').is_dir():
            raise ValueError('Select the Unity project folder containing Assets.')
        for path in (self.source, self.host):
            if not path.is_file() or path.suffix.lower() not in unity_stage.TEXT:
                raise ValueError('Expected Unity shader source: ' + str(path))
            if project and project not in path.parents:
                raise ValueError('Source must belong to the selected Unity project: ' + str(path))
        self.text = self.read(self.host)
        version_file = project/'ProjectSettings/ProjectVersion.txt' if project else None
        match = (re.search(r'm_EditorVersion:\s*([\w.]+)', unity_stage.read(version_file))
                 if version_file and version_file.is_file() else None)
        self.version = match[1] if match else ''
        hub = Path(os.environ.get('ProgramFiles', 'C:/Program Files'))/'Unity/Hub/Editor'
        editor = (Path(job['editor']).resolve() if job.get('editor')
                  else hub/self.version/'Editor/Unity.exe')
        # Stage.locate already understands locked, embedded and version-suffixed packages.
        self.stage = unity_stage.Stage(None, project, self.host, editor)
        self.cg = self.stage.cg.resolve()
        self.stage.allowed_roots.append(self.cg)
        self.programs = list(self._programs(job))
        if not self.programs:
            raise ValueError('No HLSLPROGRAM or CGPROGRAM found in the selected host.')

    def read(self, path):
        # Only detached source copies are overlaid on an existing dependency tree.
        return self.overrides[path] if path in self.overrides else unity_stage.read(path)

    def locate(self, name, parent):
        found = self.stage.locate(name, parent)
        if found:
            return found
        path = (self.cg/name).resolve()
        if self.cg in path.parents and path.suffix.lower() in unity_stage.TEXT and path.is_file():
            return path
        return None

    def _pragmas(self, text, parent, seen):
        yield from _PRAGMA.findall(text.replace('\\\n', '  '))
        for kind, name in _INCLUDE.findall(text):
            if kind == 'include_with_pragmas':
                path = self.locate(name, parent)
                if path and path not in seen:
                    seen.add(path)
                    yield from self._pragmas(_clean(self.read(path)), path.parent, seen)

    def _programs(self, job):
        clean = _clean(self.text)
        if self.host.suffix.lower() != '.shader':
            kernels = unity_stage.KERNEL.findall(clean)
            if not kernels and not re.search(r'#\s*pragma\s+(vertex|fragment)\b', clean):
                if not job.get('entry') or job.get('stage') not in _STAGES:
                    raise ValueError('Select the .shader or .compute host for this include, '
                                     'or specify a standalone stage and entry point.')
            for name, defines in kernels or [('', '')]:
                yield self._program(name or self.host.stem, 0, clean, False, name, defines, job)
            return

        # Track the containing SubShader and Pass, ignoring braces in code blocks
        # and strings. Shared HLSLINCLUDE blocks apply only to their own scope.
        mask = _BLOCK.sub(lambda m: ' ' * len(m[0]), clean)
        mask = re.sub(r'"(?:\\.|[^"\\])*"', lambda m: ' ' * len(m[0]), mask)
        shared = []
        stack = []
        previous = 0
        for block in _BLOCK.finditer(clean):
            for tag in re.finditer(r'\b(SubShader|Pass)\s*\{|[{}]', mask[previous:block.start()], re.I):
                if tag[0] == '}':
                    if stack:
                        stack.pop()
                else:
                    stack.append(((tag[1] or '').lower(), previous + tag.end()))
            previous = block.end()
            scope = next((p for key, p in reversed(stack) if key == 'subshader'), 0)
            start = next((p for key, p in reversed(stack) if key == 'pass'), scope)
            code = '#line {} "Source.hlsl"\n{}\n'.format(
                clean.count('\n', 0, block.start(3)) + 1, block[3])
            if block[2].lower() == 'include':
                shared.append((scope, code))
                continue
            prefix = clean[start:block.start()]
            label = (re.search(r'\bName\s*"([^"]+)"', prefix, re.I) or
                     re.search(r'"LightMode"\s*=\s*"([^"]+)"', prefix, re.I))
            lod = re.search(r'\bLOD\s+(\d+)', mask[scope:start], re.I)
            code = ''.join(body for owner, body in shared if owner in (0, scope)) + code
            yield self._program(label[1] if label else 'Pass', int(lod[1]) if lod else 0,
                                code, block[1].lower() == 'cg', '', '', job)

    def _program(self, name, lod, code, cg, kernel, defines, job):
        info = dict(name=name, lod=lod, vert='', frag='', comp=kernel, keywords=[])
        targets = []
        for kind, args in self._pragmas(code, self.host.parent, {self.host}):
            words = args.split()
            if not words:
                continue
            if kind in ('vertex', 'fragment'):
                info[kind[:4]] = words[0]
            elif kind == 'target' and re.fullmatch(r'\d\.\d', words[0]):
                targets.append((int(words[0].replace('.', '')), words[1:]))
            elif kind.startswith(('multi_compile', 'shader_feature')):
                for key in words:
                    if key.strip('_') and re.fullmatch(_IDENT, key) and key not in info['keywords']:
                        info['keywords'].append(key)
        if self.host.suffix.lower() != '.shader' and not kernel and job.get('entry'):
            if job.get('stage') in _STAGES:
                info[job['stage']] = job['entry']
        info['target'] = max([v for v, cond in targets if not cond] or [50 if kernel else 25])
        return info, code, cg, defines.split(), targets


def describe(job, root):
    return {'passes': [info for info, *_ in _Input(job).programs]}


class _Staged:
    """Translate only literal includes to private ASCII aliases, leaving all #if logic to HLSL."""
    def __init__(self, data, tmp, dxc):
        self.data, self.tmp, self.dxc = data, tmp, dxc
        self.aliases, self.files = {}, {}

    def write(self, path, code=None):
        if path in self.aliases:
            return self.aliases[path]
        alias = 'Source.hlsl' if code is not None else 'Dep%04d.hlsl' % len(self.aliases)
        self.aliases[path] = alias
        original = self.data.text if code is not None else self.data.read(path)
        self.files[alias] = (path, original)
        if code is None:
            code = _clean(original)
        if len(self.files) > 1024:
            raise ValueError('Too many Unity shader includes.')
        # Unity accepts this macro on GLES, but DXC rejects a raw #error in a
        # replacement list even when unused. Keep its failure on actual use.
        code = code.replace('#error #funcName is not supported on GLES 3.0',
                            'UnsupportedGLESFunction_##funcName()')
        if re.search(r'#\s*include', _INCLUDE.sub('', code).replace('\\\n', '')):
            raise ValueError('Use literal, single-line #include directives: ' + str(path))

        def dependency(match):
            name = match[2]
            target = self.data.locate(name, path.parent)
            if not target:
                # Optional console packages usually appear in inactive branches.
                return '#error Missing Unity include: ' + name
            return '#include "{}"'.format(self.write(target))

        code = _INCLUDE.sub(dependency, code)
        if self.tmp is not None:
            (self.tmp/alias).write_text(code, encoding='utf-8-sig' if self.dxc else 'utf8')
        return alias

    def map_sources(self, ops):
        active = {self.data.source, self.data.host}
        for group in ('instructionLines', 'instructionFunctions', 'instructionBlocks', 'instructionAsm'):
            for row in ops.get(group, []):
                if not row.get('file'):
                    continue
                key = row['file'].replace('\\', '/')
                if key.startswith('./'):
                    key = key[2:]
                if key not in self.files:
                    raise ValueError('Unrecognized debug filename: ' + key)
                path = self.files[key][0]
                row['file'] = path.as_posix()
                active.add(path)
        if self.data.source not in self.aliases:
            raise ValueError('The selected pass does not include ' + self.data.source.name)
        sources = [dict(file=p.as_posix(), text=txt) for p, txt in self.files.values() if p in active]
        sources.sort(key=lambda item: item['file'] != self.data.source.as_posix())
        return sources


def _defines(data, platform, stage, target, keys, cg):
    if platform not in ('Vulkan', 'GLES3', 'D3D11'):
        raise ValueError('Unknown Unity shader platform.')
    names = ['SHADER_API_' + platform.upper(), 'SHADER_STAGE_' + _STAGES[stage][0].upper(),
             'SHADER_TARGET=' + str(target)]
    if platform != 'D3D11':
        names.extend(['SHADER_API_MOBILE', 'UNITY_PLATFORM_ANDROID'])
    else:
        names.extend(['SHADER_API_DESKTOP', 'UNITY_PLATFORM_WIN'])
    if data.version:
        digits = re.match(r'(\d+)\.(\d+)\.(\d+)', data.version)
        if digits:
            names.append('UNITY_VERSION=' + str(int(digits[1])*100 + int(digits[2])*10 + int(digits[3])))
    if not cg:
        names.append('UNITY_COMPILER_HLSL')
    names.extend(texture + '_' + precision + '=' + texture
                 for texture in ('Texture2D', 'TextureCube', 'Texture3D', 'Texture2DArray')
                 for precision in ('half', 'float'))
    for key in keys:
        if not re.fullmatch(_IDENT + r'(?:=[\w.+-]+)?', key):
            raise ValueError('Invalid keyword or kernel definition: ' + key)
        if key.strip('_'):
            names.append(key)
    return [s if '=' in s else s + '=1' for s in dict.fromkeys(names)]


def _entry_call(blob, entry):
    """Prove that the SPIR-V entry calls DXC's separately named source function."""
    # metrics.spirv_details already validated instruction lengths. OpFunctionCall
    # targets must be checked by ID, never by assuming function adjacency.
    pos, caller = 20, None
    entries, targets, calls = set(), set(), set()
    name = entry.encode('ascii') + b'\0'
    while pos < len(blob):
        op, words = struct.unpack_from('<HH', blob, pos)
        if not words or pos + words * 4 > len(blob):
            return False
        if op == 15 and words >= 4 and blob.startswith(name, pos + 12, pos + words * 4):
            entries.add(struct.unpack_from('<I', blob, pos + 8)[0])
        elif op == 5 and words >= 3 and blob.startswith(b'src.' + name, pos + 8, pos + words * 4):
            targets.add(struct.unpack_from('<I', blob, pos + 4)[0])
        elif op == 54 and words == 5:
            caller = struct.unpack_from('<I', blob, pos + 8)[0]
        elif op == 56:
            caller = None
        elif op == 57 and words >= 4 and caller in entries:
            calls.add(struct.unpack_from('<I', blob, pos + 12)[0])
        pos += words * 4
    return len(entries) == len(targets) == 1 and entries != targets and targets <= calls


def _mark_wrapper(blob, entry, ops, spans):
    functions = ops.get('instructionFunctions', [])
    entries = [i for i, f in enumerate(functions) if f.get('name') == entry]
    source = [f for f in functions if f.get('name') == 'src.' + entry]
    if len(entries) != 1 or len(source) != 1 or not ops.get('instructionAsm'):
        return
    fn = functions[entries[0]]
    decl = [s for s in spans if s['name'] == entry and s['file'] == fn['file']
            and s['line'] == fn['line']]
    if len(decl) != 1 or not _entry_call(blob, entry):
        return
    rows = [r for r in ops['instructionAsm'] if r['function'] == entries[0] and
            r['file'] == fn['file'] and r['line'] == fn['line']]
    if not rows or len(rows) > decl[0]['count']:
        return
    categories = dict.fromkeys(ops['instructionCategories'], 0)
    for row in rows:
        row['wrapper'] = True
        categories[row['category']] += 1
    decl[0]['wrapper'] = dict(count=len(rows), categories=categories)


def profile(job, root, scratch, data=None, analyze=None):
    data = data or _Input(job)
    index = int(job.get('passIndex', 0))
    stage = job.get('stage')
    if not 0 <= index < len(data.programs) or stage not in _STAGES:
        raise ValueError('Select an available pass and stage.')
    info, code, cg, kernel_defines, targets = data.programs[index]
    entry = (job.get('entry') or info[stage]).strip()
    if not re.fullmatch(_IDENT, entry):
        raise ValueError('A valid entry point is required for the selected stage.')
    keys = (job.get('keywords') or '').split()
    platform = job.get('platform') or 'Vulkan'
    target = max([info['target']] + [v for v, cond in targets if set(cond).intersection(keys)])
    if cg:
        code = '#include "HLSLSupport.cginc"\n#include "UnityShaderVariables.cginc"\n' + code
    glslang = root.parent/'replaylab/tools/glslang.exe'
    compiler = root/'rga_tool/utils/dx12/dxc/dxc.exe'
    if not compiler.is_file():
        compiler = root.parent/'replaylab/tools/dxc/bin/dxc.exe'
    # Legacy UnityCG.cginc uses combined samplers. DXC rejects -Gec with -spirv.
    dxc = not cg and compiler.is_file()
    if not dxc:
        compiler = glslang
        if not compiler.is_file():
            raise FileNotFoundError('Install the portable DXC or glslang compiler.')

    optimization = ('-O3' if dxc else 'default') if job.get('optimized', True) is True else '-Od'

    def compile_stage(stage, entry, output):
        if not re.fullmatch(_IDENT, entry):
            raise ValueError('No entry point for the {} stage of this pass.'.format(stage))
        defines = _defines(data, platform, stage, target, keys + kernel_defines, cg)
        if dxc:
            args = ['-spirv', '-Zi', optimization, '-HV', '2016', '-T', _STAGES[stage][1] + '_6_0',
                    '-E', entry, '-Fo', output, '-no-warnings']
        else:
            args = ['-D', '-V', '-g', '--auto-map-bindings', '--auto-map-locations',
                    '-S', stage, '-e', entry, '-o', output]
            if optimization == '-Od':
                args.append(optimization)
            if cg:
                args.append('--hlsl-dx9-compatible')
        cmd = [str(compiler)] + args + ['-D'+d for d in defines] + [filename]
        proc = subprocess.run(cmd, cwd=work, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, timeout=60,
                              creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
        message = proc.stdout.decode('utf8', 'replace')
        if proc.returncode or 'Entry point not found' in message or not (tmp/output).is_file():
            for alias, (path, _) in staged.files.items():
                message = message.replace('./' + alias, path.as_posix()).replace(alias, path.as_posix())
            raise ValueError(compiler.name + ' compilation failed\n' + message[:3000])
        blob = (tmp/output).read_bytes()
        result = dict(passName=info['name'], passIndex=index, entry=entry, stage=stage,
                      platform=platform, keywords=' '.join(keys), compiler=compiler.name,
                      optimization=optimization, target=target, defines=defines,
                      sha256=metrics.digest(blob), lod=info['lod'])
        if analyze is not None:
            # Compare before the temporary SPIR-V is removed, without carrying
            # disassembly or the large source text payload into the diff.
            return analyze(result, blob, tmp/output, staged, compiler)
        ops = metrics.spirv_details(blob, stage, glslang)
        sources = staged.map_sources(ops)
        ops['source'] = 'Unity HLSL → {} debug SPIR-V ({})'.format(compiler.name, optimization)
        spans = source_functions.spans(sources, ops) if ops.get('functionOps') else []
        if dxc:
            _mark_wrapper(blob, entry, ops, spans)
        return dict(result, ops=ops, sources=sources, spans=spans)

    with tempfile.TemporaryDirectory(dir=str(scratch)) as work:
        tmp = Path(work)
        staged = _Staged(data, tmp, dxc)
        filename = staged.write(data.host, code)
        for path in data.required_paths:
            if path not in staged.aliases:
                raise ValueError('The selected pass does not include ' + path.name)
        result = compile_stage(stage, entry, 'module.spv')
        if job.get('dualStage') is True and stage in ('vert', 'frag'):
            peer = 'frag' if stage == 'vert' else 'vert'
            try:
                result['peer'] = compile_stage(peer, info[peer], 'peer.spv')
            except Exception as exc:
                if analyze is not None and info[peer]:
                    raise
                result['peerError'] = str(exc) or type(exc).__name__
        return result
