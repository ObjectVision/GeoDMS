# Copyright (C) 1998-2026 Object Vision B.V.
# License: GNU GPL 3
"""Reads what GeoDmsRun writes to its stdout and stderr (#1356).

GeoDmsRun interleaves three kinds of lines: log lines, which start with a severity and a time
stamp ('[E][2026-11-29 03:15:22][1][progress]...'), the results of its commands (the HTML of
@statistics and @valueinfo, the JSON lines of @list, the text of @sourcedescr), and its own
progress lines ('Read configuration file ...', 'Update [[/item]]'). A failure is reported as a
line that starts with 'Failure:', followed by the lines that continue it, up to a line that starts
with 'Context:'; the same text comes again in a log line with severity E. A configuration that
cannot be read is reported with 'Failure to read configuration file' and 'Last ErrMsg:'.
"""

from __future__ import annotations

import html
import json
import re

_LOG_LINE = re.compile(r'^\[(?P<sev>.)\]\[\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\]\[\d+\]\[[^\]]*\](?P<text>.*)$')
_TAG = re.compile(r'<[^>]+>')
_BLANKS = re.compile(r'[ \t]+')
_CLIPBOARD = re.compile(r'<A href="clipboard:(?P<tsv>.*?)">copy-to-clipboard', re.S)
_VALUE_INFO = re.compile(r'<BODY[^>]*>(?P<body>.*?)</BODY>', re.S | re.I)

MAX_MESSAGES = 20  # of each kind, so that a configuration that fails everywhere does not flood the client

# the lines on stderr that start a message: a failed item, and a configuration that could not be read
_BLOCK_STARTS = ('Failure:', 'Last ErrMsg:')
# the lines on stderr about an argument of the command line
_ARG_ERROR = re.compile(r"^(Item .* not found|Item path '.*' is not valid: .*|@list: '.*' names no item: .*"
                        r"|Failure to read configuration file .*)$")


def output_lines(output: str) -> list[str]:
    return output.replace('\r\n', '\n').replace('\r', '\n').split('\n')


def messages(output: str) -> dict[str, list[str]]:
    """The errors and warnings in the output, each once, in the order GeoDmsRun wrote them."""
    errors: list[str] = []
    warnings: list[str] = []
    lines = output_lines(output)
    i = 0
    while i < len(lines):
        line = lines[i]
        if _ARG_ERROR.match(line):
            _add(errors, line.strip())
            i += 1
            continue
        prefix = next((p for p in _BLOCK_STARTS if line.startswith(p)), None)
        if prefix:
            block = [line[len(prefix):].strip()]
            i += 1
            while i < len(lines) and not lines[i].lstrip().startswith('Context:') and not _LOG_LINE.match(lines[i]):
                if lines[i].strip():
                    block.append(lines[i].strip())
                i += 1
            _add(errors, '\n'.join(block))
            continue
        m = _LOG_LINE.match(line)
        if m:
            text = m.group('text').strip()
            if m.group('sev') in 'EF' and not text.startswith('ErrorLevel up to') and not text.startswith('GeoDmsRun failed with code'):
                if not any(text in e or e.split('\n')[0] in text for e in errors):
                    _add(errors, _drop_item_prefix(text))
            elif m.group('sev') == 'W':
                _add(warnings, text)
        i += 1
    return {'errors': errors[:MAX_MESSAGES], 'warnings': warnings[:MAX_MESSAGES]}


def _drop_item_prefix(text: str) -> str:
    return re.sub(r'^\[\[[^\]]*\]\]\s*', '', text)


def _add(target: list[str], text: str) -> None:
    if text and text not in target:
        target.append(text)


def statistics(output: str) -> list[dict]:
    """The tab-separated copy that @statistics writes inside its HTML, one dict per item."""
    result = []
    for m in _CLIPBOARD.finditer(output):
        values: dict[str, str] = {}
        for row in html.unescape(m.group('tsv')).replace('\r\n', '\n').split('\n'):
            if '\t' in row:
                key, value = row.split('\t', 1)
                values[key.strip()] = value.strip()
        item = values.pop('Item name', '')
        result.append({'item': item, 'statistics': values})
    return result


def html_to_text(fragment: str) -> str:
    text = re.sub(r'<BR\s*/?>|</P>|<P[^>]*>|</TR>', '\n', fragment, flags=re.I)
    text = re.sub(r'</TD>', '\t', text, flags=re.I)
    text = html.unescape(_TAG.sub('', text))
    lines = []
    for line in text.split('\n'):
        line = _BLANKS.sub(' ', line).strip()
        if line:
            lines.append(line)
    return '\n'.join(lines)


def value_info(output: str) -> list[str]:
    """The Value Info pages that @valueinfo writes, as text."""
    return [html_to_text(m.group('body')) for m in _VALUE_INFO.finditer(output)]


def json_lines(output: str) -> list[dict]:
    """The JSON objects that @list writes, one per line."""
    result = []
    for line in output_lines(output):
        line = line.strip()
        if line.startswith('{') and line.endswith('}'):
            try:
                result.append(json.loads(line))
            except json.JSONDecodeError:
                pass
    return result


def plain_text(output: str) -> str:
    """The output without its log lines and its progress lines, such as what @sourcedescr writes."""
    keep = []
    for line in output_lines(output):
        if _LOG_LINE.match(line) or line.startswith('Update [[') or line.startswith('Read configuration file') \
                or line.startswith('LocalDataDir:') or line.startswith('@@@@@'):
            continue
        keep.append(line.rstrip())
    return '\n'.join(keep).strip()


def version(output: str) -> tuple[str, str]:
    """The version that GeoDmsRun names in the first line of its usage text ('GeoDmsRun of GeoDms
    20.30.0 [windows-x64] [<build date>]'): the number, and the whole description."""
    m = re.search(r'GeoDmsRun of (GeoDms (\d+\.\d+\.\d+)[^\r\n]*)', output)
    return (m.group(2), m.group(1).strip()) if m else ('', '')
