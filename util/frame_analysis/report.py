import json
import re
from pathlib import Path


def application_folder(root, capture):
    """Prefer an exact capture mapping or matching session over a filename hint."""
    path = Path(capture).resolve()
    name = ''
    for cfg in (root/'applications.json', path.parent/'session.json'):
        try:
            if cfg.stat().st_size > 1024 * 1024:
                continue
            record = json.loads(cfg.read_text(encoding='utf-8-sig'))
            if cfg.name == 'applications.json':
                name = record.get(str(path), '')
            elif (record.get('capture') and Path(record['capture']) == path
                  and record.get('captureBytes') == path.stat().st_size):
                name = record.get('target')
            if isinstance(name, str) and name.strip():
                break
            name = ''
        except (OSError, ValueError, TypeError, AttributeError):
            continue
    if not name:
        name = re.split(r'_(?:\d{4}\.\d{2}\.\d{2}_|frame\d+\b)', path.stem, 1,
                        flags=re.I)[0]
    name = re.sub(r'[<>:"/\\|?*\x00-\x1f]', '_', name)[:48].strip(' .')
    if not name or Path(name).is_reserved():
        name = 'RDC'
    return root/name


def render(root, results):
    from report_markdown import write_markdown
    if results.get('unity'):
        from unity_report import build
        # The unmodified compiler records stay in results.json. Both reports use the same tables.
        results = dict(results)
        results['unityTables'] = build(results.pop('unity'))
    template = Path(__file__).with_name('report.html').read_text(encoding='utf8')
    # Encode '<' so a marker or uniform name cannot close the script element.
    with (root/'index.html').open('w',encoding='utf8') as stream:
        head,tail = template.split('/*REPORT_DATA*/')
        stream.write(head)
        for part in json.JSONEncoder(ensure_ascii=True,allow_nan=False,separators=(',',':')).iterencode(results):
            stream.write(part.replace('<','\\u003c'))
        stream.write(tail)
    write_markdown(root, results)
