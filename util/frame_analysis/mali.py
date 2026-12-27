"""Run Arm Mali Offline Compiler on shaders exported from an RDC."""
import json
import os
import re
import shutil
import subprocess
import tempfile
from contextlib import contextmanager
from pathlib import Path

SPIRV_MAGIC = b'\x03\x02#\x07'
CREATE_NO_WINDOW = getattr(subprocess, 'CREATE_NO_WINDOW', 0)


def _ascii_path(path):
    if not re.search(r'[^\x00-\x7f]', str(path)):
        return path
    # 8.3 aliases are not always enabled on portable volumes.
    import ctypes
    buf = ctypes.create_unicode_buffer(32768)
    length = ctypes.windll.kernel32.GetShortPathNameW(str(path), buf, len(buf))
    if 0 < length < len(buf) and not re.search(r'[^\x00-\x7f]', buf.value):
        return Path(buf.value)
    return None


@contextmanager
def _compiler_path(executable):
    # Some Windows MOC versions silently enumerate zero GPUs when the path
    # to their graphics backends contains non-ASCII characters.
    short = _ascii_path(executable) if os.name == 'nt' else executable
    if short:
        yield short
        return
    graphics = executable.parent/'graphics'
    if graphics.resolve() != graphics or not graphics.is_dir():
        yield executable
        return
    drivers = [p for p in graphics.glob('Mali-*.dll') if p.is_file() and p.resolve() == p]
    if not drivers:
        yield executable
        return
    with tempfile.TemporaryDirectory(prefix='bread-moc-') as temp:
        root = _ascii_path(Path(temp))
        if not root:
            yield executable
            return
        # Only stage this installation's executable and graphics backends.
        # Keep them separate from shader inputs and remove them on exit.
        (root/'graphics').mkdir()
        for driver in drivers:
            shutil.copyfile(str(driver), str(root/'graphics'/driver.name))
        staged = root/'malioc.exe'
        shutil.copyfile(str(executable), str(staged))
        yield staged


def _cycle_vectors(performance):
    pipelines = performance.get('pipelines', [])
    result = {}
    for field in ('longest_path_cycles', 'shortest_path_cycles', 'total_cycles'):
        value = performance.get(field, {})
        counts = value.get('cycle_count', []) if isinstance(value, dict) else []
        result[field] = {
            'boundPipelines': value.get('bound_pipelines', []),
            'byPipeline': dict(zip(pipelines, counts)),
        }
    return result


def summarize(report):
    """Extract stable metrics while retaining the full vendor JSON separately."""
    if not isinstance(report, dict):
        raise ValueError('Mali Offline Compiler returned a non-object JSON report')
    schema = report.get('schema', {})
    if schema.get('name') != 'performance':
        raise ValueError('Mali Offline Compiler JSON schema is not a performance report')
    summaries = []
    for shader in report.get('shaders', []):
        variants = []
        for variant in shader.get('variants', []):
            performance = variant.get('performance', {})
            props = {item.get('name'): item.get('value') for item in shader.get('properties', [])
                     if isinstance(item, dict) and item.get('name')}
            props.update({item.get('name'): item.get('value') for item in variant.get('properties', [])
                          if isinstance(item, dict) and item.get('name')})
            variants.append({
                'name': variant.get('name', ''),
                'pipelines': _cycle_vectors(performance),
                'properties': props,
            })
        summaries.append({
            'core': shader.get('hardware', {}).get('core'),
            'architecture': shader.get('hardware', {}).get('architecture'),
            'revision': shader.get('hardware', {}).get('revision'),
            'api': shader.get('shader', {}).get('api'),
            'stage': shader.get('shader', {}).get('type'),
            'warnings': shader.get('warnings', []),
            'errors': shader.get('errors', []),
            'variants': variants,
        })
    return {'schema': schema, 'producer': report.get('producer', {}), 'shaders': summaries}


def _command(executable, source, api, core, entry):
    if not re.fullmatch(r'[A-Za-z0-9_. -]{1,80}', core or ''):
        return None, 'Enter a valid Mali core name from the installed MOC core list'
    raw = source.read_bytes()
    spirv = raw.startswith(SPIRV_MAGIC)
    api_name = (api or '').lower()
    if spirv and 'vulkan' not in api_name:
        return None, 'SPIR-V from a non-Vulkan capture is not analyzed as a Vulkan shader'
    if not spirv and 'opengl' not in api_name and 'gles' not in api_name:
        return None, 'MOC input is supported for Vulkan SPIR-V and OpenGL ES shaders'
    suffix = '.spv' if spirv else '.' + source.suffix.lstrip('.').lower()
    if suffix not in ('.spv', '.vert', '.tesc', '.tese', '.geom', '.frag', '.comp'):
        return None, 'MOC does not accept the exported shader stage or encoding'
    args = [str(executable), '--format', 'json', '-c', core]
    if spirv:
        args.extend(['--vulkan', '--spirv'])
        if entry and entry != 'main':
            args.extend(['--name', entry])
    else:
        args.append('--opengles')
    return args, None


def analyze(executable, source, api, core, entry, output_dir, timeout=120):
    """Return explicit status and normalized data for one captured shader."""
    executable = Path(executable).expanduser().resolve()
    source = Path(source)
    if not executable.is_file():
        return {'status': 'unavailable', 'reason': 'Mali Offline Compiler executable was not found'}
    if not source.is_file():
        return {'status': 'unavailable', 'reason': 'Exported shader file was not found'}
    args, reason = _command(executable, source, api, core, entry)
    if reason:
        return {'status': 'unsupported', 'reason': reason}

    output_dir = Path(output_dir)
    output_dir.mkdir(parents=True, exist_ok=True)
    report_path = output_dir / (source.name + '.malioc.json')
    with tempfile.TemporaryDirectory(prefix='bread-malioc-') as temp:
        input_suffix = '.spv' if source.read_bytes().startswith(SPIRV_MAGIC) else source.suffix.lower()
        input_path = Path(temp) / ('shader' + input_suffix)
        input_path.write_bytes(source.read_bytes())
        command = args + [input_path.name]
        display_command = ['malioc.exe'] + command[1:-1] + ['<exported shader>']
        try:
            with _compiler_path(executable) as compiler:
                command[0] = str(compiler)
                proc = subprocess.run(command, cwd=temp, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                      stderr=subprocess.PIPE, timeout=timeout,
                                      creationflags=CREATE_NO_WINDOW)
        except subprocess.TimeoutExpired as err:
            return {'status': 'timeout', 'command': display_command,
                    'reason': 'Mali Offline Compiler exceeded {} seconds'.format(timeout),
                    'diagnostic': str(err)[:1000]}
        except OSError as err:
            return {'status': 'error', 'reason': str(err)}

    text = proc.stdout.decode('utf-8-sig', 'replace')
    diagnostic = proc.stderr.decode('utf-8-sig', 'replace')
    base = {'command': display_command, 'exitCode': proc.returncode}
    try:
        raw = json.loads(text)
    except (ValueError, TypeError):
        return dict(base, status='error', reason='MOC did not return JSON',
                    diagnostic=(text + '\n' + diagnostic)[:12000])
    try:
        summary = summarize(raw)
    except (ValueError, TypeError, AttributeError) as err:
        report_path.write_text(json.dumps(raw, ensure_ascii=False, indent=2), encoding='utf-8')
        return dict(base, status='error', reason=str(err), report=report_path.name)
    report_path.write_text(json.dumps(raw, ensure_ascii=False, indent=2), encoding='utf-8')
    result = dict(base, status='ok' if proc.returncode == 0 else 'error',
                  report=report_path.name, data=summary)
    if not summary['shaders'] or proc.returncode != 0 or any(item.get('errors') for item in summary['shaders']):
        result['status'] = 'error'
    return result


def list_cores(executable, timeout=10):
    """Read exact target core names from the user's installed MOC."""
    executable = Path(executable).expanduser().resolve()
    if not executable.is_file():
        raise FileNotFoundError(str(executable))
    with _compiler_path(executable) as compiler:
        return _list_cores(compiler, timeout)


def _list_cores(executable, timeout):
    output = ''
    for args in ([str(executable), '--list', '--format', 'json'],
                 [str(executable), '--list']):
        proc = subprocess.run(args, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              timeout=timeout, creationflags=CREATE_NO_WINDOW)
        output = proc.stdout.decode('utf-8-sig', 'replace')
        if proc.returncode == 0:
            try:
                listing = json.loads(output)
                cores = [item.get('core') for item in listing.get('cores', [])
                         if isinstance(item, dict) and item.get('core')]
                if cores:
                    return cores
            except (ValueError, TypeError, AttributeError):
                pass
            break
    # Text output is retained as a fallback for older MOC versions.
    cores = []
    for line in output.splitlines():
        match = re.match(r'^\s*((?:Mali|Immortalis)[A-Za-z0-9 -]+?)(?:\s{2,}|$)', line)
        if match:
            name = match.group(1).strip()
            if name and name not in cores:
                cores.append(name)
    if not cores and proc.returncode:
        raise RuntimeError(output[:1500])
    return cores
