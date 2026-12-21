import json
from pathlib import Path


def render(root, results):
    template = Path(__file__).with_name('report.html').read_text(encoding='utf8')
    # Encode '<' so a marker or uniform name cannot close the script element.
    with (root/'index.html').open('w',encoding='utf8') as stream:
        head,tail = template.split('/*REPORT_DATA*/')
        stream.write(head)
        for part in json.JSONEncoder(ensure_ascii=True,allow_nan=False,separators=(',',':')).iterencode(results):
            stream.write(part.replace('<','\\u003c'))
        stream.write(tail)
