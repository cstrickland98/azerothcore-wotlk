#!/usr/bin/env python3
"""Map threading error-ID check.

Every map-threading message names an error ID (MT-R01, ...). The IDs are declared in one table in
code, the RULE_* constants in src/server/game/Maps/MapThreading.h:

    constexpr char const* RULE_WRITE_NOT_OWNED = "MT-R01";

Each ID needs a section in doc/MapThreading.md whose heading is the ID itself ("### MT-R01"), so the
link doc/MapThreading.md#mt-r01 that messages point to resolves.

Fails (exit 1) when:
  - a table ID has no section in the doc;
  - two RULE_* constants share an ID;
  - an MT-Rnn string literal under src/server is not in the table (IDs live in the table only).
Warns when the doc has a section for an ID that is not in the table.
Exit 2 when the header or the doc is missing.

Usage:
    python apps/codestyle/mt-error-ids.py [--root DIR]
"""

import argparse
import os
import re
import sys

HEADER_REL = 'src/server/game/Maps/MapThreading.h'
DOC_REL = 'doc/MapThreading.md'
SCAN_REL = 'src/server'
SOURCE_EXTS = ('.cpp', '.h')

ID_PATTERN = r'MT-R\d{2,}'
rule_regex = re.compile(r'\b(RULE_[A-Z0-9_]+)\s*(?:=|\{)\s*"(' + ID_PATTERN + r')"')
heading_regex = re.compile(r'^#{1,6}[ \t]+(' + ID_PATTERN + r')[ \t]*$', re.MULTILINE)
literal_regex = re.compile(r'"(' + ID_PATTERN + r')"')
line_comment_regex = re.compile(r'//[^\n]*')
block_comment_regex = re.compile(r'/\*.*?\*/', re.DOTALL)


def read_text(path):
    with open(path, 'r', encoding='utf-8') as f:
        return f.read()


def strip_comments(text):
    # Keeps newlines so line numbers stay right; string literals with // inside are rare enough here
    text = block_comment_regex.sub(lambda m: re.sub(r'[^\n]', ' ', m.group()), text)
    return line_comment_regex.sub('', text)


def line_of(text, offset):
    return text.count('\n', 0, offset) + 1


def collect_table(header_path):
    """Return {id: [(constant, line), ...]} from the RULE_* constants."""
    text = strip_comments(read_text(header_path))
    table = {}
    for m in rule_regex.finditer(text):
        table.setdefault(m.group(2), []).append((m.group(1), line_of(text, m.start())))
    return table


def collect_literals(scan_root, header_path):
    """Return [(path, line, id)] for MT-Rnn string literals outside the table header."""
    found = []
    header_norm = os.path.normcase(os.path.abspath(header_path))
    for root, _, files in os.walk(scan_root):
        for name in files:
            if not name.endswith(SOURCE_EXTS):
                continue
            path = os.path.join(root, name)
            if os.path.normcase(os.path.abspath(path)) == header_norm:
                continue
            try:
                text = read_text(path)
            except (OSError, UnicodeDecodeError):
                continue
            if 'MT-R' not in text:
                continue
            code = strip_comments(text)
            for m in literal_regex.finditer(code):
                found.append((path, line_of(code, m.start()), m.group(1)))
    return found


def main():
    parser = argparse.ArgumentParser(description='Map threading error-ID check.')
    parser.add_argument('--root', default=os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                                                        '..', '..')),
                        help='core repository root (default: two levels above this script)')
    args = parser.parse_args()

    header_path = os.path.join(args.root, HEADER_REL)
    doc_path = os.path.join(args.root, DOC_REL)
    for path in (header_path, doc_path):
        if not os.path.isfile(path):
            print(f'mt-error-ids: {path} not found')
            return 2

    table = collect_table(header_path)
    doc_ids = set(heading_regex.findall(read_text(doc_path)))
    errors = []

    if not table:
        errors.append(f'{HEADER_REL}: no RULE_* error-ID constants found (expected RULE_X = "MT-Rnn")')

    for error_id, constants in sorted(table.items()):
        if len(constants) > 1:
            names = ', '.join(f'{name} (line {line})' for name, line in constants)
            errors.append(f'{HEADER_REL}: {error_id} is declared more than once: {names}')
        if error_id not in doc_ids:
            name, line = constants[0]
            errors.append(f'{HEADER_REL}:{line}: {error_id} ({name}) has no section in {DOC_REL}; '
                          f'add a heading "### {error_id}" under "Error IDs"')

    for path, line, error_id in collect_literals(os.path.join(args.root, SCAN_REL), header_path):
        if error_id not in table:
            rel = os.path.relpath(path, args.root).replace(os.sep, '/')
            errors.append(f'{rel}:{line}: error ID {error_id} is not in the RULE_* table in {HEADER_REL}; '
                          f'declare it there and use the constant')

    for error_id in sorted(doc_ids - set(table)):
        print(f'mt-error-ids: warning: {DOC_REL} has a section for {error_id}, which is not in the code table')

    for error in errors:
        print(f'mt-error-ids: {error}')

    if errors:
        return 1

    print(f'mt-error-ids: {len(table)} error ID(s), each with a section in {DOC_REL}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
