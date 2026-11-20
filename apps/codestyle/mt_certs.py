"""Fingerprints of the map-threading allowlist certificates (rule MT061 of mt-check.py).

Each certified row of the allowlist (MapThreadingAllowlist.cpp in the core,
src/Script/PlayerbotsMapThreadingAllowlist.cpp in the module) claims that some code is safe in a colour pass. The claim
was made by reading that code at a commit. This file finds the code each row depends on (its anchor), hashes it with
comments and whitespace removed, and compares the hash with the one recorded in apps/codestyle/mt-certs.lock. A
mismatch means the code changed since it was read, so the claim must be read again.

Anchors by row kind:
  SmartAction/SmartEvent/SmartTarget  the case group of the enum value in SmartScript::ProcessAction / ProcessEvent /
                                      GetTargets (labels that share one block are one group)
  Script / NamedScript                the script's class (or struct) body and its out-of-line member functions
  Hook                                the set of functions that call the ScriptMgr functions raising the hook
  extra                               functions or classes listed for a key in apps/codestyle/mt-certs.anchors

What it does not see: changes deeper in the code an anchor calls, unless the callee is listed as an extra anchor.
Those stay covered by the runtime checks of a checks build.

The lint (MT061) reads only the working tree. git is used by --certs --bootstrap, --since, --show and the
reachability check.
"""

import datetime
import difflib
import hashlib
import os
import re
import subprocess
import sys

LOCK_REL = 'apps/codestyle/mt-certs.lock'
ANCHORS_REL = 'apps/codestyle/mt-certs.anchors'
CORE_ALLOWLIST = 'src/server/game/Maps/MapThreadingAllowlist.cpp'
MODULE_ALLOWLIST = 'src/Script/PlayerbotsMapThreadingAllowlist.cpp'
SMART_FILE = 'src/server/game/AI/SmartScripts/SmartScript.cpp'
SCRIPT_DEFINES_DIR = 'src/server/game/Scripting/ScriptDefines/'
HOOK_CALLER_DIR = 'src/server/'
KEEP_TAG_PATTERN = 'cert-keep/*'
SOURCE_EXTS = ('.cpp', '.h')
ALL_FILES = '*'      # lock file column for anchors searched across the tree on every run

SMART_SWITCHES = {
    'SmartAction': ('ProcessAction', 'GetActionType'),
    'SmartEvent': ('ProcessEvent', 'GetEventType'),
    'SmartTarget': ('GetTargets', 'GetTargetType'),
}

commit_regex = re.compile(r'^[0-9a-f]{7,40}$')
comment_or_literal_regex = re.compile(
    r'R"([^()\\ \t\r\n]{0,16})\(.*?\)\1"'
    r'|//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'', re.DOTALL)
token_regex = re.compile(
    r'R"([^()\\ \t\r\n]{0,16})\(.*?\)\1"|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|\w+|\S', re.DOTALL)
string_literal_regex = re.compile(r'"((?:\\.|[^"\\\n])*)"')
case_label_regex = re.compile(r'\bcase\s+(\w+)\s*:(?!:)|\bdefault\s*:(?!:)')
function_tail_regex = re.compile(
    r'\s*(?:(?:const|override|noexcept|final|volatile)\b\s*|&&?\s*|->\s*[\w:<>,*&\s]+?)*(?::[^;{]*)?\{')
scriptmgr_call_regex = re.compile(r'\bsScriptMgr\s*->\s*(\w+)\s*\(')
hook_enum_regex = re.compile(r'\b[A-Z][A-Z0-9]*HOOK_\w+\b')
call_or_definition_regex = re.compile(r'(?<![\w:.>])(\w+)\s*\(')
script_class_regex = re.compile(
    r'(?:CALL_ENABLED_\w*HOOKS\w*\s*\(\s*|(?:ScriptRegistry|ExecuteScript)\s*<\s*)(\w+Script)\b')


# ---------------------------------------------------------------------------------------------
# Source text helpers

def mask(text):
    """Comments and literals blanked, offsets and line breaks kept."""
    return comment_or_literal_regex.sub(lambda m: re.sub(r'[^\n]', ' ', m.group()), text)


def normalize(raw):
    """The tokens of the code with comments and all whitespace removed."""
    no_comments = comment_or_literal_regex.sub(lambda m: ' ' if m.group().startswith('/') else m.group(), raw)
    return ' '.join(m.group() for m in token_regex.finditer(no_comments))


def match_brace(masked, open_idx):
    depth = 0
    for m in re.compile(r'[{}]').finditer(masked, open_idx):
        depth += 1 if m.group() == '{' else -1
        if depth == 0:
            return m.start()
    return -1


def line_of(text, idx):
    return text.count('\n', 0, idx) + 1


def definition_span(masked, name_start, paren_idx):
    """Span of a function definition whose parameter list opens at paren_idx, None for a call or declaration."""
    j = name_start - 1
    while j >= 0 and masked[j].isspace():
        j -= 1
    if j >= 0 and (masked[j] == '.' or masked[j - 1:j + 1] == '->'):
        return None
    depth, i = 0, paren_idx
    while i < len(masked):
        if masked[i] == '(':
            depth += 1
        elif masked[i] == ')':
            depth -= 1
            if depth == 0:
                break
        i += 1
    tail = function_tail_regex.match(masked, i + 1)
    if not tail:
        return None
    close = match_brace(masked, tail.end() - 1)
    return (name_start, close + 1) if close >= 0 else None


def function_spans(masked, name):
    """Every definition of the function `name` (plain or Class::Name), from its name to its closing brace."""
    parts = [re.escape(p) for p in name.split('::')]
    regex = re.compile(r'(?<![\w:])' + r'\s*::\s*'.join(parts) + r'\s*\(')
    spans = []
    for m in regex.finditer(masked):
        span = definition_span(masked, m.start(), m.end() - 1)
        if span:
            spans.append(span)
    return spans


def function_bodies(text, masked, name):
    return [text[a:b] for a, b in function_spans(masked, name)]


def class_bodies(text, masked, name):
    """The class or struct `name` defined in the text (with its body) and its out-of-line member functions."""
    found = []
    for m in re.finditer(r'\b(?:class|struct)\s+' + re.escape(name) + r'\b[^;{()]*\{', masked):
        close = match_brace(masked, m.end() - 1)
        if close >= 0:
            found.append(text[m.start():close + 1])
    if not found:
        return []
    for m in re.finditer(r'(?<![\w:])' + re.escape(name) + r'\s*::\s*~?\w+\s*\(', masked):
        span = definition_span(masked, m.start(), m.end() - 1)
        if span:
            found.append(text[span[0]:span[1]])
    return found


class Reader:
    """Source files of the working tree, or of a commit (through git cat-file)."""

    def __init__(self, root, commit=None):
        self.root = root
        self.commit = commit
        self._cache = {}
        self._proc = None

    def read(self, rel):
        if rel in self._cache:
            return self._cache[rel]
        text = None
        if self.commit is None:
            try:
                with open(os.path.join(self.root, rel), encoding='utf-8', errors='replace', newline='') as f:
                    text = f.read()
            except OSError:
                text = None
        else:
            text = self._cat(rel)
        if text is not None:
            text = text.replace('\r\n', '\n')
        self._cache[rel] = text
        return text

    def _cat(self, rel):
        if self._proc is None:
            self._proc = subprocess.Popen(['git', '-C', self.root, 'cat-file', '--batch'], stdin=subprocess.PIPE,
                                          stdout=subprocess.PIPE)
        self._proc.stdin.write(f'{self.commit}:{rel}\n'.encode())
        self._proc.stdin.flush()
        header = self._proc.stdout.readline().decode().split()
        if len(header) < 3 or header[1] != 'blob':
            return None
        data = self._proc.stdout.read(int(header[2]))
        self._proc.stdout.read(1)
        return data.decode('utf-8', errors='replace')

    def files_containing(self, prefix, needle):
        if self.commit is None:
            result = []
            for d, _, names in os.walk(os.path.join(self.root, prefix)):
                for n in names:
                    if n.endswith(SOURCE_EXTS):
                        rel = os.path.relpath(os.path.join(d, n), self.root).replace('\\', '/')
                        text = self.read(rel)
                        if text is not None and needle in text:
                            result.append(rel)
            return sorted(result)
        out = git(self.root, ['grep', '-l', '-F', '-e', needle, self.commit, '--', prefix])
        if out is None:
            return []
        rels = [line.split(':', 1)[1] for line in out.splitlines() if ':' in line]
        return sorted(r for r in rels if r.endswith(SOURCE_EXTS))

    def masked(self, rel):
        key = ('masked', rel)
        if key not in self._cache:
            text = self.read(rel)
            self._cache[key] = None if text is None else mask(text)
        return self._cache[key]

    def close(self):
        if self._proc is not None:
            self._proc.stdin.close()
            self._proc.wait()
            self._proc = None


def git(root, args):
    try:
        proc = subprocess.run(['git', '-C', root] + args, capture_output=True, text=True, encoding='utf-8',
                              errors='replace')
    except OSError:
        return None
    return proc.stdout if proc.returncode == 0 else None


# ---------------------------------------------------------------------------------------------
# Allowlist rows

class Row:
    def __init__(self, key, commit, line, kind, name, extra=None):
        self.key = key          # e.g. SmartAction:SMART_ACTION_CAST
        self.commit = commit    # the certifiedAt / classifiedAt hash of the C++ row
        self.line = line        # line of the row in the allowlist file
        self.kind = kind        # SmartAction, SmartEvent, SmartTarget, Script, NamedScript, Hook, Extra
        self.name = name        # enum value, script name, hook enumerator or script class (whole-type hook rows)
        self.extra = extra


def table_body(text, masked, table):
    m = re.search(r'\b' + re.escape(table) + r'\b[^;{]*?\{', masked)
    if not m:
        return None
    close = match_brace(masked, m.end() - 1)
    return (m.end(), close) if close >= 0 else None


def top_groups(masked, start, end):
    """Brace groups directly inside [start, end)."""
    groups, depth, open_idx = [], 0, None
    for m in re.compile(r'[{}]').finditer(masked, start, end):
        if m.group() == '{':
            if depth == 0:
                open_idx = m.start()
            depth += 1
        else:
            depth -= 1
            if depth == 0 and open_idx is not None:
                groups.append((open_idx, m.start() + 1))
    return groups


def last_commit(raw):
    """The certifiedAt string of a row, None when the row is UNCERTIFIED or has none."""
    if re.search(r'\bUNCERTIFIED\b', raw):
        return None
    strings = string_literal_regex.findall(raw)
    if strings and commit_regex.match(strings[-1]):
        return strings[-1]
    return None


def allowlist_rel(root):
    if os.path.isfile(os.path.join(root, CORE_ALLOWLIST)):
        return CORE_ALLOWLIST
    if os.path.isfile(os.path.join(root, MODULE_ALLOWLIST)):
        return MODULE_ALLOWLIST
    return None


def read_rows(root):
    """Certified rows of the allowlist in the working tree; uncertified rows make no claim and are skipped."""
    rel = allowlist_rel(root)
    if rel is None:
        return None, []
    reader = Reader(root)
    text = reader.read(rel)
    masked = reader.masked(rel)
    rows = []

    for kind in SMART_SWITCHES:
        span = table_body(text, masked, kind + 'Entries')
        if not span:
            continue
        for g0, g1 in top_groups(masked, *span):
            raw = text[g0:g1]
            m = re.search(r'\b(SMART_\w+)', raw)
            commit = last_commit(raw)
            if m and commit:
                rows.append(Row(f'{kind}:{m.group(1)}', commit, line_of(text, g0), kind, m.group(1)))

    for table in ('ScriptEntries', 'PlayerbotsScriptEntries'):
        span = table_body(text, masked, table)
        if not span:
            continue
        for g0, g1 in top_groups(masked, *span):
            raw = text[g0:g1]
            strings = string_literal_regex.findall(raw)
            hook = re.search(r'ScriptHookKind::\w+\s*,\s*([\w:]+)', raw)
            commit = last_commit(raw)
            if strings and hook and commit:
                hook_name = hook.group(1).split('::')[-1]
                rows.append(Row(f'Script:{strings[0]}:{hook_name}', commit, line_of(text, g0), 'Script',
                                strings[0]))

    span = table_body(text, masked, 'NamedScriptEntries')
    if span:
        for g0, g1 in top_groups(masked, *span):
            raw = text[g0:g1]
            strings = string_literal_regex.findall(raw)
            kind = re.search(r'NamedScriptKind::(\w+)', raw)
            commit = last_commit(raw)
            if strings and kind and commit:
                rows.append(Row(f'NamedScript:{kind.group(1)}:{strings[0]}', commit, line_of(text, g0),
                                'NamedScript', strings[0]))

    whys = {}
    for m in re.finditer(r'\bconstexpr\s+HookWhy\s+(\w+)\s*\{', masked):
        close = match_brace(masked, m.end() - 1)
        whys[m.group(1)] = last_commit(text[m.start():close + 1])
    for m in re.finditer(r'\b(\w+)HookEntries\s*\[\s*\]\s*=\s*\{', masked):
        close = match_brace(masked, m.end() - 1)
        script_class = m.group(1) + 'Script'
        for h in re.finditer(r'\bHOOK\(\s*(\w+)\s*,\s*(\w+)\s*\)', masked[m.end():close]):
            commit = whys.get(h.group(2))
            if commit:
                rows.append(Row(f'Hook:{h.group(1)}', commit, line_of(text, m.end() + h.start()), 'Hook',
                                h.group(1)))
        for h in re.finditer(r'\bALL_SCRIPT_HOOKS\s*,\s*\w+\s*,\s*(\w+)\.pass', masked[m.end():close]):
            commit = whys.get(h.group(1))
            if commit:
                rows.append(Row(f'Hook:{script_class}:*', commit, line_of(text, m.end() + h.start()), 'Hook',
                                script_class))

    return rel, rows


def read_extra_anchors(root):
    """apps/codestyle/mt-certs.anchors: KEY<TAB>path<TAB>Function or class:Name. Keys not in the allowlist (such as
    Foundation) are lock entries of their own."""
    anchors = {}
    path = os.path.join(root, ANCHORS_REL)
    if not os.path.isfile(path):
        return anchors
    with open(path, encoding='utf-8') as f:
        for n, line in enumerate(f, 1):
            line = line.rstrip('\n')
            if not line.strip() or line.lstrip().startswith('#'):
                continue
            parts = line.split('\t')
            if len(parts) != 3:
                raise ValueError(f'{ANCHORS_REL}:{n}: expected KEY<TAB>path<TAB>symbol')
            anchors.setdefault(parts[0], []).append((parts[1], parts[2]))
    return anchors


# ---------------------------------------------------------------------------------------------
# Anchors

class AnchorError(Exception):
    pass


class Fingerprinter:
    def __init__(self, root, reader, extra):
        self.root = root
        self.reader = reader
        self.extra = extra
        self._cases = {}
        self._helpers = None
        self._hook_funcs = None
        self._callers = None

    def smart_helpers(self):
        """The functions of SmartScript.cpp's unnamed namespaces, by name. A case block's fingerprint includes those
        it calls, directly or through each other; the Foundation's own entry covers the ones it lists."""
        if self._helpers is not None:
            return self._helpers
        text, masked = self.reader.read(SMART_FILE), self.reader.masked(SMART_FILE)
        if text is None:
            raise AnchorError(f'{SMART_FILE} not found')
        covered = {symbol for rel, symbol in self.extra.get('Foundation', []) if rel == SMART_FILE}
        helpers = {}
        for ns in re.finditer(r'\bnamespace\s*\{', masked):
            end = match_brace(masked, ns.end() - 1)
            for m in call_or_definition_regex.finditer(masked, ns.end(), end):
                name = m.group(1)
                if name in covered or name in ('if', 'for', 'while', 'switch', 'return', 'catch'):
                    continue
                span = definition_span(masked, m.start(), m.end() - 1)
                if span:
                    helpers.setdefault(name, []).append(text[span[0]:span[1]])
        self._helpers = helpers
        return helpers

    def helper_closure(self, raw):
        helpers = self.smart_helpers()
        found, todo = set(), [raw]
        while todo:
            body = mask(todo.pop())
            for name, bodies in helpers.items():
                if name not in found and re.search(r'(?<![\w:.>])' + name + r'\s*\(', body):
                    found.add(name)
                    todo += bodies
        return sorted(found)

    # SmartAI ----------------------------------------------------------------------------------

    def smart_cases(self, kind):
        if kind in self._cases:
            return self._cases[kind]
        func, getter = SMART_SWITCHES[kind]
        text, masked = self.reader.read(SMART_FILE), self.reader.masked(SMART_FILE)
        if text is None:
            raise AnchorError(f'{SMART_FILE} not found')
        spans = function_spans(masked, 'SmartScript::' + func)
        if not spans:
            raise AnchorError(f'SmartScript::{func} not found')
        sw = re.compile(r'\bswitch\s*\(\s*\w+\s*\.\s*' + getter + r'\s*\(\s*\)\s*\)\s*\{').search(
            masked, spans[0][0], spans[0][1])
        if not sw:
            raise AnchorError(f'the switch on {getter}() in SmartScript::{func} not found')
        s0, s1 = sw.end(), match_brace(masked, sw.end() - 1)
        labels = []
        depth, pos = 0, s0
        for m in case_label_regex.finditer(masked, s0, s1):
            depth += masked.count('{', pos, m.start()) - masked.count('}', pos, m.start())
            pos = m.start()
            if depth == 0:
                labels.append((m.start(), m.end(), m.group(1)))
        # labels with nothing between them share the block after the last one
        cases, group, group_start = {}, [], None
        for i, (l0, l1, name) in enumerate(labels):
            group.append(name)
            group_start = l0 if group_start is None else group_start
            nxt = labels[i + 1][0] if i + 1 < len(labels) else s1
            if masked[l1:nxt].strip() or i + 1 == len(labels):
                for n in group:
                    if n:
                        cases[n] = text[group_start:nxt]
                group, group_start = [], None
        self._cases[kind] = cases
        return cases

    # Hooks ------------------------------------------------------------------------------------

    def hook_funcs(self):
        """ScriptMgr functions per hook enumerator and per script class (for whole-type rows)."""
        if self._hook_funcs is not None:
            return self._hook_funcs
        by_hook, by_class = {}, {}
        for rel in self.reader.files_containing(SCRIPT_DEFINES_DIR, 'ScriptMgr::'):
            if not rel.endswith('.cpp'):
                continue
            text, masked = self.reader.read(rel), self.reader.masked(rel)
            for m in re.finditer(r'\bScriptMgr\s*::\s*(\w+)\s*\(', masked):
                span = definition_span(masked, m.start(), m.end() - 1)
                if not span:
                    continue
                body = text[span[0]:span[1]]
                for h in set(hook_enum_regex.findall(body)):
                    by_hook.setdefault(h, set()).add(m.group(1))
                for c in set(script_class_regex.findall(body)):
                    by_class.setdefault(c, set()).add(m.group(1))
        self._hook_funcs = (by_hook, by_class)
        return self._hook_funcs

    def callers(self):
        """ScriptMgr function -> the functions that call it through sScriptMgr, as path:Function."""
        if self._callers is not None:
            return self._callers
        callers = {}
        for rel in self.reader.files_containing(HOOK_CALLER_DIR, 'sScriptMgr'):
            masked = self.reader.masked(rel)
            spans = None
            for m in scriptmgr_call_regex.finditer(masked):
                if spans is None:
                    spans = brace_spans(masked)
                callers.setdefault(m.group(1), set()).add(f'{rel}:{enclosing_function(masked, spans, m.start())}')
        self._callers = callers
        return callers

    # Rows -------------------------------------------------------------------------------------

    def resolve_files(self, row):
        """Files holding a class anchor (searched once, then recorded in the lock)."""
        if row.kind not in ('Script', 'NamedScript'):
            return []
        prefixes = ['src/'] if allowlist_rel(self.root) == MODULE_ALLOWLIST else ['src/server/scripts/',
                                                                                  'src/server/game/']
        for name in (row.name, row.name + 'AI'):
            for prefix in prefixes:
                for rel in self.reader.files_containing(prefix, name):
                    masked = self.reader.masked(rel)
                    if re.search(r'\b(?:class|struct)\s+' + re.escape(name) + r'\b[^;{()]*\{', masked):
                        files = [rel]
                        if rel.endswith('.h'):
                            cpp = rel[:-2] + '.cpp'
                            if self.reader.read(cpp) is not None:
                                files.append(cpp)
                        return files
        raise AnchorError(f'no class or struct {row.name} (or {row.name}AI) found')

    def pieces(self, key, row, files):
        """The anchor texts of a row, each as (label, raw text)."""
        result = []
        if row is not None:
            if row.kind in SMART_SWITCHES:
                cases = self.smart_cases(row.kind)
                func = SMART_SWITCHES[row.kind][0]
                case = cases.get(row.name, f'<no case label {row.name} in SmartScript::{func}>')
                result.append((f'{SMART_FILE} case {row.name}', case))
                helpers = self.smart_helpers()
                for name in self.helper_closure(case):
                    result += [(f'{SMART_FILE} {name}', body) for body in helpers[name]]
            elif row.kind in ('Script', 'NamedScript'):
                for name in (row.name, row.name + 'AI'):
                    found = []
                    for rel in files:
                        text = self.reader.read(rel)
                        if text is not None:
                            found += [(f'{rel} {name}', b) for b in class_bodies(text, self.reader.masked(rel), name)]
                    if found:
                        result += found
                        break
                if not result:
                    raise AnchorError(f'no class or struct {row.name} in {", ".join(files)}')
            elif row.kind == 'Hook':
                by_hook, by_class = self.hook_funcs()
                funcs = by_class.get(row.name) if row.name.endswith('Script') else by_hook.get(row.name)
                callers = self.callers()
                names = sorted(funcs or [])
                lines = [f'ScriptMgr::{f} <- {c}' for f in names for c in sorted(callers.get(f, ()))]
                if not names:
                    lines = [f'<no ScriptMgr function raises {row.name}>']
                result.append((f'callers of {row.name}', '\n'.join(lines) or '<no callers>'))
        for rel, symbol in self.extra.get(key, []):
            text = self.reader.read(rel)
            if text is None:
                raise AnchorError(f'{rel} (extra anchor {symbol}) not found')
            masked = self.reader.masked(rel)
            if symbol.startswith('class:'):
                bodies = class_bodies(text, masked, symbol[len('class:'):])
            else:
                bodies = function_bodies(text, masked, symbol)
            if not bodies:
                raise AnchorError(f'{symbol} not found in {rel}')
            result += [(f'{rel} {symbol}', b) for b in bodies]
        return result

    def fingerprint(self, key, row, files):
        pieces = self.pieces(key, row, files)
        digest = hashlib.sha1()
        for label, raw in pieces:
            digest.update(label.split(' ', 1)[-1].encode())
            digest.update(b'\0')
            digest.update(normalize(raw).encode())
            digest.update(b'\0')
        return digest.hexdigest()[:16]


def brace_spans(masked):
    spans, stack = [], []
    for m in re.compile(r'[{}]').finditer(masked):
        if m.group() == '{':
            stack.append(m.start())
        elif stack:
            spans.append((stack.pop(), m.start()))
    spans.sort()
    return spans


def enclosing_function(masked, spans, pos):
    """Name of the outermost function-like block around pos."""
    for o, c in spans:
        if o > pos:
            break
        if c < pos:
            continue
        cut = max(masked.rfind(';', 0, o), masked.rfind('}', 0, o), masked.rfind('{', 0, o))
        header = re.sub(r'(?:\s*\b(?:const|override|noexcept|final)\b)+\s*$', '', masked[cut + 1:o].rstrip())
        header = re.sub(r'\)\s*:[^;{]*$', ')', header) if ')' in header else header
        if not header.endswith(')'):
            continue
        depth, i = 0, len(header) - 1
        while i >= 0:
            if header[i] == ')':
                depth += 1
            elif header[i] == '(':
                depth -= 1
                if depth == 0:
                    break
            i -= 1
        name = re.search(r'((?:\w+\s*::\s*)*~?\w+)\s*$', header[:max(i, 0)])
        if name and name.group(1).split('::')[-1].strip() not in ('if', 'for', 'while', 'switch', 'catch'):
            return re.sub(r'\s+', '', name.group(1))
    return '<file scope>'


# ---------------------------------------------------------------------------------------------
# Lock file

LOCK_HEADER = [
    '# Fingerprints of the map-threading allowlist certificates (mt-check.py MT061).',
    '# KEY<TAB>hash<TAB>commit read<TAB>date<TAB>anchor files (* = searched each run)',
    '# The hash covers the code the row depends on, with comments and whitespace removed. Update a row with',
    '#   python apps/codestyle/mt-check.py --certs --recertify KEY',
    '# after reading the change (--certs --show KEY), or mark the C++ row UNCERTIFIED.',
]


class LockEntry:
    def __init__(self, key, digest, commit, date, files):
        self.key, self.digest, self.commit, self.date, self.files = key, digest, commit, date, files


def read_lock(root):
    path = os.path.join(root, LOCK_REL)
    if not os.path.isfile(path):
        return None
    entries = {}
    with open(path, encoding='utf-8') as f:
        for line in f:
            line = line.rstrip('\n')
            if not line or line.startswith('#'):
                continue
            key, digest, commit, date, files = line.split('\t')
            entries[key] = LockEntry(key, digest, commit, date, [] if files in ('', ALL_FILES) else files.split(','))
    return entries


def write_lock(root, entries):
    path = os.path.join(root, LOCK_REL)
    with open(path, 'w', encoding='utf-8', newline='\n') as f:
        f.write('\n'.join(LOCK_HEADER) + '\n')
        for key in sorted(entries):
            e = entries[key]
            f.write(f'{key}\t{e.digest}\t{e.commit}\t{e.date}\t{",".join(e.files) or ALL_FILES}\n')


def lock_keys(rows, extra):
    """Lock keys: one per certified row, plus extra-anchor keys that are not rows (the shared foundation)."""
    keys = {r.key: r for r in rows}
    for key in extra:
        keys.setdefault(key, None)
    return keys


# ---------------------------------------------------------------------------------------------
# MT061 (lint)

def lint(root):
    """(allowlist path, line, message) for every row whose anchor no longer matches the lock. Nothing when the
    repository has no lock file."""
    entries = read_lock(root)
    if entries is None:
        return []
    rel, rows = read_rows(root)
    if rel is None:
        return []
    try:
        extra = read_extra_anchors(root)
    except ValueError as e:
        return [(ANCHORS_REL, 1, str(e))]
    keys = lock_keys(rows, extra)
    fp = Fingerprinter(root, Reader(root), extra)
    problems = []
    for key, row in sorted(keys.items()):
        line = row.line if row else 1
        entry = entries.get(key)
        if entry is None:
            problems.append((rel, line, f'certificate {key} has no fingerprint in {LOCK_REL}'))
            continue
        try:
            digest = fp.fingerprint(key, row, entry.files)
        except AnchorError as e:
            problems.append((rel, line, f'certificate {key}: {e}'))
            continue
        if digest != entry.digest:
            problems.append((rel, line, f'certificate {key} is stale: its code changed since {entry.commit}'))
    for key in sorted(set(entries) - set(keys)):
        problems.append((LOCK_REL, 1, f'{key} is in the lock but not a certified allowlist row'))
    return problems


# ---------------------------------------------------------------------------------------------
# --certs commands

def short(root, ref):
    out = git(root, ['rev-parse', '--short=9', ref])
    return out.strip() if out else None


def commit_date(root, ref):
    out = git(root, ['log', '-1', '--format=%cs', ref])
    return out.strip() if out else datetime.date.today().isoformat()


def reachable(root, commit):
    if git(root, ['merge-base', '--is-ancestor', commit, 'HEAD']) is not None:
        return True
    out = git(root, ['tag', '--contains', commit, '-l', KEEP_TAG_PATTERN])
    return bool(out and out.strip())


def bootstrap(root, rows, extra, keys):
    """Lock entries hashed at each row's certifiedAt commit, so rows changed since then show as stale."""
    head = short(root, 'HEAD')
    tree = Fingerprinter(root, Reader(root), extra)
    at_commit = {}
    entries, report = {}, []
    for key, row in sorted(keys.items()):
        commit = row.commit if row else head
        try:
            files = tree.resolve_files(row) if row else []
        except AnchorError as e:
            report.append(f'{key}: unresolved at HEAD: {e}')
            entries[key] = LockEntry(key, 'unresolved', commit, commit_date(root, commit), [])
            continue
        if commit not in at_commit:
            at_commit[commit] = Fingerprinter(root, Reader(root, commit), extra)
        try:
            old = at_commit[commit].fingerprint(key, row, files)
        except AnchorError as e:
            old = 'missing'
            report.append(f'{key}: anchor missing at {commit}: {e}')
        now = tree.fingerprint(key, row, files)
        entries[key] = LockEntry(key, old, commit, commit_date(root, commit), files)
        if old != now and old != 'missing':
            report.append(f'{key}: stale (changed since {commit})')
    for f in at_commit.values():
        f.reader.close()
    return entries, report


def anchor_text(fp, key, row, files):
    try:
        return '\n\n'.join(f'// {label}\n{raw}' for label, raw in fp.pieces(key, row, files)).splitlines()
    except AnchorError as e:
        return [f'<{e}>']


def certs_main(root, args):
    rel, rows = read_rows(root)
    if rel is None:
        print(f'mt-check: no map-threading allowlist under {root}', file=sys.stderr)
        return 2
    try:
        extra = read_extra_anchors(root)
    except ValueError as e:
        print(f'mt-check: {e}', file=sys.stderr)
        return 2
    keys = lock_keys(rows, extra)
    entries = read_lock(root)

    if args.bootstrap:
        if entries is not None and not args.force:
            print(f'mt-check: {LOCK_REL} exists; --bootstrap rewrites it only with --force', file=sys.stderr)
            return 2
        entries, report = bootstrap(root, rows, extra, keys)
        write_lock(root, entries)
        for line in report:
            print(line)
        print(f'mt-check: {LOCK_REL} written ({len(entries)} entries, {len(report)} to triage)')
        return 0

    if entries is None:
        print(f'mt-check: no {LOCK_REL}; create it with --certs --bootstrap', file=sys.stderr)
        return 2

    def known(key):
        if key not in keys:
            print(f'mt-check: {key} is not a certified allowlist row or anchors key', file=sys.stderr)
            return False
        return True

    if args.show:
        if not known(args.show):
            return 2
        row, entry = keys[args.show], entries.get(args.show)
        tree = Fingerprinter(root, Reader(root), extra)
        files = entry.files if entry else (tree.resolve_files(row) if row else [])
        now = anchor_text(tree, args.show, row, files)
        if entry is None or entry.digest in ('missing', 'unresolved'):
            print('\n'.join(now))
            return 0
        old_fp = Fingerprinter(root, Reader(root, entry.commit), extra)
        old = anchor_text(old_fp, args.show, row, files)
        old_fp.reader.close()
        diff = list(difflib.unified_diff(old, now, f'{args.show} at {entry.commit}', f'{args.show} now',
                                         lineterm='', n=4))
        print('\n'.join(diff) if diff else f'{args.show}: no change in the anchor text since {entry.commit}')
        return 0

    if args.recertify:
        head = short(root, 'HEAD')
        tree = Fingerprinter(root, Reader(root), extra)
        targets = sorted(keys) if args.recertify == ['all'] else args.recertify
        for key in targets:
            if not known(key):
                return 2
            row = keys[key]
            try:
                files = tree.resolve_files(row) if row else []
                digest = tree.fingerprint(key, row, files)
            except AnchorError as e:
                print(f'mt-check: {key}: {e}', file=sys.stderr)
                return 1
            old = entries.get(key)
            if old is None or old.digest != digest or old.files != files:
                entries[key] = LockEntry(key, digest, head, datetime.date.today().isoformat(), files)
                print(f'{key}: recertified at {head}')
        for key in sorted(set(entries) - set(keys)):
            del entries[key]
            print(f'{key}: dropped (no longer a certified row)')
        write_lock(root, entries)
        return 0

    if args.since:
        tree = Fingerprinter(root, Reader(root), extra)
        base = Fingerprinter(root, Reader(root, args.since), extra)
        changed = []
        for key, row in sorted(keys.items()):
            entry = entries.get(key)
            files = entry.files if entry else []
            try:
                before = base.fingerprint(key, row, files)
            except AnchorError:
                before = 'missing'
            try:
                after = tree.fingerprint(key, row, files)
            except AnchorError:
                after = 'missing'
            if before != after:
                changed.append(key)
        base.reader.close()
        for key in changed:
            print(f'{key}: anchor changed since {args.since}')
        print(f'mt-check: {len(changed)} certificate(s) to read again since {args.since}')
        return 1 if changed else 0

    # Default: the lint findings plus commits that git could lose
    status = 0
    for path, line, message in lint(root):
        print(f'{path}:{line}: MT061 {message}')
        status = 1
    commits = {e.commit for e in entries.values()} | {r.commit for r in rows}
    for commit in sorted(commits):
        if not reachable(root, commit):
            print(f'mt-check: certificate commit {commit} is neither an ancestor of HEAD nor under a '
                  f'{KEEP_TAG_PATTERN} tag; tag it so git keeps it')
            status = 1
    if status == 0:
        print(f'mt-check: {len(entries)} certificates match their code')
    return status
