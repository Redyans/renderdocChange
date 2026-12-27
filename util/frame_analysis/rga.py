"""Run Radeon GPU Analyzer on Vulkan SPIR-V shaders exported from an RDC."""
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

SPIRV_MAGIC = b'\x03\x02#\x07'
CREATE_NO_WINDOW = getattr(subprocess, 'CREATE_NO_WINDOW', 0)
ASIC_PATTERN = re.compile(r'(?i)\bgfx[0-9a-f]{3,5}\b')
ISA_INSTRUCTION_PATTERN = re.compile(r'//\s*[0-9a-fA-F]{8,16}:')


def _validate(source, api, stage, core):
    if not re.fullmatch(r'gfx[0-9a-fA-F]{3,5}', core or ''):
        return 'Select an AMD ASIC codename from the installed RGA list'
    if (api or '').lower() != 'vulkan':
        return 'RGA offline integration currently supports Vulkan captures only'
    if not source.is_file() or not source.read_bytes().startswith(SPIRV_MAGIC):
        return 'RGA offline integration requires captured Vulkan SPIR-V'
    if stage not in ('vert', 'tesc', 'tese', 'geom', 'frag', 'comp'):
        return 'RGA offline integration does not support this Vulkan shader stage'
    return None


def list_asics(executable, timeout=20):
    """Return Radeon ASIC codenames advertised by the installed RGA build."""
    executable = Path(executable).expanduser().resolve()
    if not executable.is_file():
        raise FileNotFoundError(str(executable))
    command = [str(executable), '-s', 'vk-spv-offline', '--list-asics']
    try:
        proc = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              timeout=timeout, creationflags=CREATE_NO_WINDOW)
    except subprocess.TimeoutExpired:
        raise RuntimeError('RGA ASIC listing timed out')
    text = proc.stdout.decode('utf-8-sig', 'replace')
    if proc.returncode:
        raise RuntimeError(text[:2500] or 'RGA failed to list ASICs')
    result = []
    for item in ASIC_PATTERN.findall(text):
        item = item.lower()
        if item not in result:
            result.append(item)
    return result


def _read_text(path, limit=6000000):
    try:
        if path.is_file() and path.stat().st_size <= limit:
            with path.open('r', encoding='utf-8-sig', errors='replace') as stream:
                return stream.read()
    except OSError:
        pass
    return ''


def analyze(executable, source, api, stage, core, output_dir, timeout=180):
    """Compile one captured SPIR-V module and retain ISA/statistics artifacts."""
    executable = Path(executable).expanduser().resolve()
    source = Path(source)
    output_dir = Path(output_dir)
    if not executable.is_file():
        return {'status': 'unavailable', 'reason': 'Radeon GPU Analyzer executable was not found'}
    reason = _validate(source, api, stage, core)
    if reason:
        return {'status': 'unsupported', 'reason': reason}

    output_dir.mkdir(parents=True, exist_ok=True)
    artifacts = {}
    try:
        with tempfile.TemporaryDirectory(prefix='bread-rga-') as temp:
            work = Path(temp)
            input_path = work / ('shader.' + stage + '.spv')
            input_path.write_bytes(source.read_bytes())
            isa_path = work / 'shader-isa'
            stats_path = work / 'shader-stats.csv'
            command = [str(executable), '-s', 'vk-spv-offline', '-c', core,
                       '--isa', str(isa_path), '--analysis', str(stats_path),
                       '--' + stage, str(input_path)]
            display_command = ['rga.exe', '-s', 'vk-spv-offline', '-c', core,
                               '--isa', '<ISA output>', '--analysis', '<statistics output>',
                               '--' + stage, '<exported shader.spv>']
            try:
                proc = subprocess.run(command, cwd=temp, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                      stderr=subprocess.PIPE, timeout=timeout,
                                      creationflags=CREATE_NO_WINDOW)
            except subprocess.TimeoutExpired:
                return {'status': 'timeout', 'command': display_command,
                    'reason': 'RGA exceeded {} seconds'.format(timeout)}

            stdout = proc.stdout.decode('utf-8-sig', 'replace')
            stderr = proc.stderr.decode('utf-8-sig', 'replace')
            if proc.returncode:
                return {'status': 'error', 'command': display_command,
                        'exitCode': proc.returncode,
                        'reason': (stdout + '\n' + stderr)[:6000] or 'RGA compilation failed'}

            produced = {
                'isa': sorted(work.glob('*' + isa_path.name + '*.amdisa')),
                'statistics': sorted(work.glob('*shader-stats*.csv')),
            }
            for label, paths in produced.items():
                if paths:
                    path = paths[0]
                    target = output_dir / (source.name + '.rga.' + path.name.rsplit('.', 1)[-1])
                    shutil.copyfile(str(path), str(target))
                    artifacts[label] = target.name
            result = {'status': 'ok', 'command': display_command, 'exitCode': proc.returncode,
                      'core': core, 'api': 'Vulkan', 'stage': stage,
                      'artifacts': artifacts, 'isaLines': None, 'instructions': None,
                      'statistics': ''}
            if 'isa' in artifacts:
                isa_text = _read_text(output_dir / artifacts['isa'])
                result['isaLines'] = len(isa_text.splitlines())
                result['instructions'] = len(ISA_INSTRUCTION_PATTERN.findall(isa_text)) or None
            if 'statistics' in artifacts:
                result['statistics'] = _read_text(output_dir / artifacts['statistics'])
            if not artifacts:
                result['status'] = 'error'
                result['reason'] = (stdout + '\n' + stderr)[:6000] or 'RGA completed without ISA or statistics files'
            elif not result['statistics'] and not result['isaLines']:
                result['reason'] = (stdout + '\n' + stderr)[:1500]
            return result
    except OSError as err:
        return {'status': 'error', 'reason': str(err)}
