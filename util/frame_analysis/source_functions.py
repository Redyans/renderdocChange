"""Associate physical debug lines with functions in supplied HLSL/GLSL sources."""
import collections
import hashlib
import re


_COMMENTS = re.compile(r'//(?:\\\n|[^\n])*|/\*[\s\S]*?(?:\*/|\Z)|'
                       r'"(?:\\.|[^"\\\n])*"|' r"'(?:\\.|[^'\\\n])*'")
_DIRECTIVES = re.compile(r'^[ \t]*#(?:\\\n|[^\n])*', re.M)
_BOUNDARY = re.compile(r'[;{}]')
_TOKEN = re.compile(r'[A-Za-z_]\w*|\S')
_IDENT = re.compile(r'[A-Za-z_]\w*')
_MODIFIERS = {'static', 'inline', 'const', 'precise', 'highp', 'mediump', 'lowp',
              'export', 'extern', 'uniform', 'volatile', 'unsigned', 'signed'}
_NOT_FUNCTION = {'if', 'else', 'for', 'do', 'while', 'switch', 'return', 'case',
                 'register', 'packoffset', 'layout', 'struct', 'cbuffer', 'tbuffer'}


def _blank(match):
    return ' ' + '\n' * match[0].count('\n')


def _parameter_hash(tokens):
    """Short overload key, independent of paths, parameter names and semantics.

    Preserve nested template/macro groups and array dimensions. This is only
    a matching hint: unresolved macros or aliases can still be ambiguous.
    """
    types, part = [], []
    depth, skip = 0, False
    for token in [m[0] for m in tokens] + [',']:
        if not depth and token == ',':
            if part:
                # Strip the identifier immediately before optional [] suffixes.
                end = part.index('[') if '[' in part else len(part)
                if (end >= 2 and _IDENT.fullmatch(part[end - 1]) and
                        part[end - 2] not in _MODIFIERS | {'in', 'inout', 'out'}):
                    del part[end - 1]
                types.append(' '.join(part))
            part, skip = [], False
        elif not depth and token in (':', '='):
            skip = True
        else:
            depth += (token in ('(', '[', '<', '{')) - (token in (')', ']', '>', '}'))
            if not skip:
                part.append(token)
    return hashlib.sha256(','.join(types).encode('utf8')).hexdigest()[:16]


def _signature(head):
    # Read backwards from { to skip parameter lists, including nested macros.
    tokens = list(_TOKEN.finditer(head))
    end = len(tokens) - 1
    if end >= 2 and tokens[end - 1][0] == ':' and _IDENT.fullmatch(tokens[end][0]):
        end -= 2  # HLSL return semantic
    if end < 3 or tokens[end][0] != ')':
        return None
    close, depth = end, 1
    while end and depth:
        end -= 1
        token = tokens[end][0]
        depth += (token == ')') - (token == '(')
    if end < 2:
        return None
    name = tokens[end - 1][0]
    start = end - 2
    if tokens[start][0] == '>':  # vector<float, 3> and similar return types
        while start and tokens[start][0] != '<':
            start -= 1
        start -= 1
    if start < 0:
        return None
    result = tokens[start][0]
    if (not _IDENT.fullmatch(name) or not _IDENT.fullmatch(result) or
            name in _NOT_FUNCTION or result in _NOT_FUNCTION):
        return None
    while start and tokens[start - 1][0] in _MODIFIERS:
        start -= 1
    return name, head.count('\n', 0, tokens[start].start()), _parameter_hash(tokens[end + 1:close])


def _ranges(text):
    text = text.replace('\r\n', '\n').replace('\r', '\n')
    text = _DIRECTIVES.sub(_blank, _COMMENTS.sub(_blank, text))
    pos, line, depth = 0, 1, 0
    for boundary in _BOUNDARY.finditer(text):
        end, token = boundary.start(), boundary[0]
        next_line = line + text.count('\n', pos, end)
        if depth:
            depth += (token == '{') - (token == '}')
            if not depth:
                yield name, first, next_line, key
        elif token == '{':
            signature = _signature(text[pos:end])
            if signature:
                name, offset, key = signature
                first, depth = line + offset, 1
        pos, line = end + 1, next_line


def _key(filename):
    path = filename.replace('\\', '/')
    if path.startswith('./'):
        path = path[2:]
    return path.casefold() if re.match(r'^[A-Za-z]:/|^//', path) else path


def spans(sources, ops):
    """Count only uniquely attributable mapped lines, including inlined code.

    An OpLine gives no reliable way to split two functions on the same line.
    Never infer a mapping by basename or by the name of the compiled function.
    """
    mapped = collections.defaultdict(dict)
    for item in ops.get('instructionLines', []):
        if item.get('file') and item.get('line', 0) > 0 and item.get('count', 0) > 0:
            mapped[_key(item['file'])][item['line']] = item
    result = []
    for source in sources:
        file = source['file']
        lines = mapped.pop(_key(file), None)
        if not lines:
            continue
        # Both sets of ranges are ordered. Walk mapped lines once per file.
        functions = list(_ranges(source['text']))
        ordered = iter(sorted(lines))
        current = next(ordered, None)
        for i, (name, first, last, key) in enumerate(functions):
            count, categories = 0, collections.Counter()
            memory = collections.Counter()
            peak, risk = 0, 0
            has_memory, has_pressure = True, False
            shared = i + 1 < len(functions) and functions[i + 1][1] == last
            while current is not None and current <= last:
                if current >= first and not (current == last and shared):
                    item = lines[current]
                    count += item['count']
                    categories.update(item['categories'])
                    if 'memoryBreakdown' in item:
                        memory.update(item['memoryBreakdown'])
                    else:
                        has_memory = False
                    has_pressure |= 'pressurePeak' in item
                    value = item.get('pressurePeak')
                    if value is None or peak is None:
                        peak, risk = None, 0
                    else:
                        peak = max(peak, value)
                        risk = max(risk, item.get('risk', 0))
                current = next(ordered, None)
            if count:
                row = dict(file=file, name=name, line=first, last=last,
                           count=count, categories=dict(categories))
                if has_memory or has_pressure:
                    row['signature'] = key
                if has_memory:
                    row['memoryBreakdown'] = dict(memory)
                if has_pressure:
                    row.update(pressurePeak=peak, risk=risk)
                result.append(row)
    return result
