#!/usr/bin/env python3
"""Map threading checker (quick regex tier).

Flags patterns that are unsafe when a map is updated by several threads at once:

  MT001  'delete' of a game object (WorldObject family, Item, Aura, Spell, Group, ...).
         Such objects must go through deferred deletion so no other thread still
         holds a pointer to them.
  MT030  A deferred / asynchronous lambda (RunOnOwner, DeferToPhaseEnd, AtPassEnd,
         AtTickEnd, AddEvent, AddCallback, WithCallback, WithPreparedCallback)
         capturing 'this', capturing by reference, or capturing a game-object
         pointer. The lambda may run after the object is gone; capture values
         and GUIDs instead.
  MT031  ObjectAccessor:: lookups inside a deferred lambda body (RunOnOwner,
         DeferToPhaseEnd, AtPassEnd, AtTickEnd). Resolve GUIDs through
         Map::FindObjectForDeferredOp or use the object passed to the lambda.

This tier is heuristic: it aims for few false positives and accepts misses.

Suppress a hit with a comment on the same line or the line directly above:
    // mt-check: allow MT030 <reason>
A reason is required.

Usage:
    python apps/codestyle/mt-check.py --quick [--base REF] [--all] [--root DIR] [--update-baseline]

By default only lines added or changed relative to REF (git diff REF, working tree
included) are checked, plus untracked files under src/. Hits listed in
<root>/apps/codestyle/mt-check.baseline are not reported. Exit code 1 if any
non-baselined hit remains.
"""

import argparse
import os
import re
import subprocess
import sys
from collections import defaultdict

DEFAULT_BASE = 'intramap-v2-start'
BASELINE_REL = os.path.join('apps', 'codestyle', 'mt-check.baseline')
SOURCE_EXTS = ('.cpp', '.h')
LOOKBACK_LINES = 60
# Paths (relative to --root, posix) where MT001 is not reported: scripts delete
# objects that never entered the world.
MT001_EXEMPT_PREFIXES = ('src/server/scripts/',)
# Paths not checked at all: separate processes without maps.
EXEMPT_PREFIXES = ('src/server/apps/authserver/',)

WORLD_OBJECT_TYPES = {
    'WorldObject', 'Unit', 'Creature', 'Player', 'Pet', 'TempSummon', 'Minion', 'Guardian',
    'Totem', 'Puppet', 'GameObject', 'Transport', 'MotionTransport', 'StaticTransport',
    'DynamicObject', 'Corpse', 'Item', 'Bag',
}
# Types that must not be deleted directly.
DELETE_TYPES = WORLD_OBJECT_TYPES | {
    'Aura', 'UnitAura', 'DynObjAura', 'AuraApplication', 'Spell', 'Group', 'Guild',
    'InstanceSave', 'Vehicle', 'GameObjectModel', 'WorldSession',
    'Map', 'InstanceMap', 'BattlegroundMap',
}
# Pointer types that must not be captured by a deferred lambda.
CAPTURE_PTR_TYPES = WORLD_OBJECT_TYPES | {
    'Aura', 'UnitAura', 'DynObjAura', 'AuraApplication', 'Spell', 'Group', 'Vehicle',
}
# Capture names treated as game-object pointers when no declaration is found nearby.
CAPTURE_PTR_NAMES = {'player', 'bot', 'creature', 'unit', 'caster', 'victim', 'me', 'gameObject', 'go'}
# Classes whose 'this' is the map (or its manager) itself; the deferred queues belong to them.
MAP_CLASSES = {'Map', 'InstanceMap', 'BattlegroundMap', 'MapMgr'}

DEFERRED_CALLS = ('RunOnOwner', 'DeferToPhaseEnd', 'AtPassEnd', 'AtTickEnd')
PHASE_END_CALLS = ('DeferToPhaseEnd', 'AtPassEnd', 'AtTickEnd')
ASYNC_CALLS = DEFERRED_CALLS + ('AddEvent', 'AddCallback', 'WithCallback', 'WithPreparedCallback',
                                 'WithChainingCallback', 'WithChainingPreparedCallback')

HINTS = {
    'MT001': 'free game objects through deferred deletion (DeferDelete) instead of delete',
    'MT030': 'capture values and ObjectGuids instead of pointers/this/references; '
             'resolve them when the lambda runs',
    'MT031': 'resolve GUIDs with Map::FindObjectForDeferredOp or use the object passed to the lambda',
}

# Same masking as codestyle-cpp.py: raw strings, comments, string and char literals.
literal_or_comment_regex = re.compile(
    r'R"([^()\\ \t\r\n]{0,16})\(.*?\)\1"'
    r'|//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'', re.DOTALL)


def blank_non_code(text):
    return literal_or_comment_regex.sub(lambda m: re.sub(r'\S', ' ', m.group()), text)


_type_alt = '|'.join(sorted(DELETE_TYPES, key=len, reverse=True))
_cap_type_alt = '|'.join(sorted(CAPTURE_PTR_TYPES, key=len, reverse=True))

delete_regex = re.compile(r'\bdelete\s+(?!\[)([^;]+?)\s*;')
cast_delete_regex = re.compile(
    r'^(?:(?:static|dynamic|reinterpret)_cast\s*<\s*(?:\w+::)*(\w+)\s*(?:const\s*)?\*\s*>'
    r'|\(\s*(?:\w+::)*(\w+)\s*\*\s*\))')
ident_regex = re.compile(r'^[A-Za-z_]\w*$')
async_call_regex = re.compile(r'(?:(\b\w+)\s*(?:\.|->)\s*)?\b(' + '|'.join(ASYNC_CALLS) + r')\s*\(')
func_def_regex = re.compile(r'(\w+)::(~?\w+)\s*\(')
suppress_regex = re.compile(r'mt-check:\s*allow\s+((?:MT\d{3}[\s,]*)+)(.*)')


def run_git(root, args):
    try:
        proc = subprocess.run(['git', '-C', root] + args, capture_output=True, text=True,
                              encoding='utf-8', errors='replace')
    except OSError:
        return None
    if proc.returncode != 0:
        return None
    return proc.stdout


def ref_exists(root, ref):
    return run_git(root, ['rev-parse', '--verify', '-q', ref + '^{commit}']) is not None


def is_source(path):
    return path.endswith(SOURCE_EXTS)


def all_source_files(root):
    out = []
    src = os.path.join(root, 'src')
    for dirpath, _, files in os.walk(src):
        for name in files:
            if is_source(name):
                full = os.path.join(dirpath, name)
                out.append(os.path.relpath(full, root).replace('\\', '/'))
    return sorted(out)


def changed_lines(root, base):
    """Return {relpath: set(lines) or None (whole file)} of lines changed vs base."""
    diff = run_git(root, ['diff', '--unified=0', '--no-color', '--no-ext-diff', base, '--', 'src'])
    if diff is None:
        return None
    result = defaultdict(set)
    current = None
    hunk_regex = re.compile(r'^@@ -\d+(?:,\d+)? \+(\d+)(?:,(\d+))? @@')
    for line in diff.splitlines():
        if line.startswith('+++ '):
            path = line[4:].strip()
            current = path[2:] if path.startswith('b/') else None
            if current is not None and not is_source(current):
                current = None
            continue
        if current is None:
            continue
        m = hunk_regex.match(line)
        if m:
            start = int(m.group(1))
            count = int(m.group(2)) if m.group(2) is not None else 1
            result[current].update(range(start, start + count))
    untracked = run_git(root, ['ls-files', '--others', '--exclude-standard', '--', 'src']) or ''
    for path in untracked.splitlines():
        path = path.strip()
        if is_source(path):
            result[path] = None
    return result


class SourceFile:
    def __init__(self, root, relpath):
        self.relpath = relpath
        self.fullpath = os.path.join(root, relpath)
        with open(self.fullpath, 'r', encoding='utf-8', errors='replace') as f:
            self.raw = f.read()
        self.masked = blank_non_code(self.raw)
        self.raw_lines = self.raw.split('\n')
        self.masked_lines = self.masked.split('\n')
        self.line_starts = [0]
        for i, ch in enumerate(self.raw):
            if ch == '\n':
                self.line_starts.append(i + 1)

    def line_of(self, offset):
        lo, hi = 0, len(self.line_starts) - 1
        while lo < hi:
            mid = (lo + hi + 1) // 2
            if self.line_starts[mid] <= offset:
                lo = mid
            else:
                hi = mid - 1
        return lo + 1  # 1-based

    def enclosing_class(self, line_no):
        f = self.enclosing_function(line_no)
        return f[0] if f else None

    def enclosing_function(self, line_no):
        """(class, function) of the definition enclosing line_no (0-column definitions only)."""
        for idx in range(line_no - 1, max(-1, line_no - 2000), -1):
            text = self.masked_lines[idx]
            if not text or text[0] in ' \t#{}/':
                continue
            if text.rstrip().endswith(';'):
                continue
            m = func_def_regex.search(text)
            if m:
                return m.group(1), m.group(2)
        return None


def match_close(text, pos, open_ch, close_ch):
    """Return index of the bracket closing text[pos] (which is open_ch), or -1."""
    depth = 0
    for i in range(pos, len(text)):
        c = text[i]
        if c == open_ch:
            depth += 1
        elif c == close_ch:
            depth -= 1
            if depth == 0:
                return i
    return -1


def skip_ws(text, pos):
    while pos < len(text) and text[pos] in ' \t\r\n':
        pos += 1
    return pos


def split_top_level(s):
    parts, depth, cur = [], 0, []
    for c in s:
        if c in '([{':
            depth += 1
        elif c in ')]}':
            depth -= 1
        if c == ',' and depth == 0:
            parts.append(''.join(cur).strip())
            cur = []
        else:
            cur.append(c)
    if ''.join(cur).strip():
        parts.append(''.join(cur).strip())
    return parts


def decl_type(sf, ident, line_no, types):
    """Look back from line_no for the nearest declaration of ident.

    Returns (type_name, is_pointer, new_line) or None when no declaration is found;
    new_line is the 0-based line of a 'new' allocation of ident, else None.
    """
    e = re.escape(ident)
    typed_ptr = re.compile(r'\b(?:\w+::)*(\w+)\s*(?:const\s*)?\*+\s*(?:const\s+)?' + e + r'\s*(?=[=;,)\[{:]|$)')
    typed_other = re.compile(r'\b(?:\w+::)*(\w+)(?:\s*<[^;]*>)?(?:\s+const)?(?:\s*[&*]+\s*|\s+)(?:const\s+)?'
                             + e + r'\s*(?=[=;,)\[{:]|$)')
    # Fresh allocations: 'new T', 'cond ? new A : new B', or an item factory.
    fresh = r'[^;]*?(?:\bnew\s+(?:\w+::)*(\w+)|\b(?:NewItemOrBag|CreateItem|CloneItem)\s*\()'
    assign_new = re.compile(r'\b' + e + r'\s*=' + fresh)
    rhs_new = re.compile(r'\s*=' + fresh)
    not_types = {'return', 'else', 'case', 'delete', 'new', 'throw', 'goto', 'sizeof', 'co_return', 'typename'}
    lo = max(0, line_no - 1 - LOOKBACK_LINES)
    for idx in range(line_no - 1, lo - 1, -1):
        text = sf.masked_lines[idx]
        if ident not in text:
            continue
        m = typed_ptr.search(text)
        if m and m.group(1) not in not_types:
            t = m.group(1)
            n = rhs_new.match(text, m.end())
            if t == 'auto':
                if n:
                    return n.group(1) or 'Item', True, idx
                n = re.search(r'\bTo(\w+)\s*\(\s*\)', text[m.end():])
                if n:
                    return n.group(1), True, None
                return None
            return t, True, (idx if n else None)
        m = assign_new.search(text)
        if m:
            return m.group(1) or 'Item', True, idx
        m = typed_other.search(text)
        if m and m.group(1) not in not_types and idx != line_no - 1:
            return m.group(1), False, None
    return None


_header_cache = {}


def member_type(root, sf, ident):
    """Type of a pointer member declared in the same-stem header (or this header)."""
    stem, ext = os.path.splitext(sf.fullpath)
    candidates = [sf] if ext == '.h' else []
    hpath = stem + '.h'
    if ext != '.h' and os.path.isfile(hpath):
        if hpath not in _header_cache:
            try:
                _header_cache[hpath] = SourceFile(root, os.path.relpath(hpath, root))
            except OSError:
                _header_cache[hpath] = None
        if _header_cache[hpath] is not None:
            candidates.append(_header_cache[hpath])
    regex = re.compile(r'\b(?:\w+::)*(\w+)\s*\*\s*' + re.escape(ident) + r'\s*(?:[;=\[{]|$)')
    for h in candidates:
        for text in h.masked_lines:
            if ident in text:
                m = regex.search(text)
                if m:
                    return m.group(1)
    return None


def find_lambda(sf, call_open):
    """Find the capture list '[' of a lambda argument of the call whose '(' is at call_open.

    Searches the call line and the next 2 lines. Returns (cap_start, cap_end) or None.
    """
    text = sf.masked
    first_line = sf.line_of(call_open)
    last_line = min(len(sf.line_starts), first_line + 2)
    limit = sf.line_starts[last_line] - 1 if last_line < len(sf.line_starts) else len(text)
    depth = 0
    i = call_open
    while i < len(text) and i <= limit:
        c = text[i]
        if c in '({':
            depth += 1
        elif c in ')}':
            depth -= 1
            if depth == 0:
                return None
        elif c == '[':
            j = i - 1
            while j >= 0 and text[j] in ' \t\r\n':
                j -= 1
            if j >= 0 and text[j] in '(,':
                end = match_close(text, i, '[', ']')
                if end != -1:
                    k = skip_ws(text, end + 1)
                    if k < len(text) and (text[k] in '({' or text.startswith('mutable', k)):
                        return i, end
        i += 1
    return None


def lambda_body(sf, cap_end):
    """Return (body_start, body_end) offsets of the lambda whose capture list ends at cap_end."""
    text = sf.masked
    k = skip_ws(text, cap_end + 1)
    if k < len(text) and text[k] == '(':
        close = match_close(text, k, '(', ')')
        if close == -1:
            return None
        k = close + 1
    # specifiers / trailing return type up to the body
    m = re.compile(r'[^{;()]*').match(text, k)
    k = m.end() if m else k
    if k >= len(text) or text[k] != '{':
        return None
    end = match_close(text, k, '{', '}')
    if end == -1:
        return None
    return k, end


class Checker:
    def __init__(self, root):
        self.root = root
        self.hits = []          # (relpath, line, rule, message, normalized text)
        self.warnings = []      # (relpath, line, message)

    def add(self, sf, line, rule, message):
        self.hits.append((sf.relpath, line, rule, message,
                          ' '.join(sf.raw_lines[line - 1].split())))

    def check_file(self, relpath):
        try:
            sf = SourceFile(self.root, relpath)
        except OSError:
            return
        if relpath.startswith(EXEMPT_PREFIXES):
            return
        text = sf.masked
        has_delete = 'delete' in text
        has_async = any(c in text for c in ASYNC_CALLS)
        if not has_delete and not has_async:
            return

        phase_end_bodies = []
        if has_async:
            self.check_lambdas(sf, phase_end_bodies)
        if has_delete and not relpath.startswith(MT001_EXEMPT_PREFIXES):
            self.check_deletes(sf, phase_end_bodies)

    def check_lambdas(self, sf, phase_end_bodies):
        text = sf.masked
        seen = set()
        for m in async_call_regex.finditer(text):
            receiver, call = m.group(1), m.group(2)
            found = find_lambda(sf, m.end() - 1)
            if not found:
                continue
            cap_start, cap_end = found
            body = lambda_body(sf, cap_end)
            if call in PHASE_END_CALLS and body:
                phase_end_bodies.append(body)
            if cap_start not in seen:
                seen.add(cap_start)
                self.check_captures(sf, call, receiver, cap_start, cap_end)
            if call in DEFERRED_CALLS and body:
                for om in re.finditer(r'\bObjectAccessor\s*::', text[body[0]:body[1]]):
                    line = sf.line_of(body[0] + om.start())
                    self.add(sf, line, 'MT031',
                             f'ObjectAccessor lookup inside a deferred lambda ({call})')

    def check_captures(self, sf, call, receiver, cap_start, cap_end):
        line = sf.line_of(cap_start)
        captures = split_top_level(sf.masked[cap_start + 1:cap_end])
        bad = []
        for cap in captures:
            cap = ' '.join(cap.split())
            if cap == 'this':
                if call == 'AddEvent' and receiver in ('m_Events', 'Events'):
                    continue
                if sf.enclosing_class(line) in MAP_CLASSES:
                    continue
                bad.append("'this'")
            elif cap == '&':
                bad.append("'&' (default by-reference)")
            elif re.match(r'^&\s*[A-Za-z_]\w*$', cap):
                bad.append(f"'{cap}' (by reference)")
            elif ident_regex.match(cap):
                if self.is_game_ptr(sf, cap, line):
                    bad.append(f"'{cap}' (game-object pointer)")
            else:
                im = re.match(r'^([A-Za-z_]\w*)\s*=\s*(.+)$', cap)
                if im:
                    name, expr = im.group(1), im.group(2).strip()
                    if expr == 'this':
                        if sf.enclosing_class(line) not in MAP_CLASSES:
                            bad.append(f"'{name} = this'")
                    elif ident_regex.match(expr):
                        if self.is_game_ptr(sf, expr, line, allow_name=False):
                            bad.append(f"'{name} = {expr}' (game-object pointer)")
                    elif re.search(r'\bTo(?:Player|Creature|Unit|GameObject|Corpse|Pet|TempSummon|Minion|Totem|'
                                   r'DynObject|Item)\s*\(\s*\)\s*$', expr):
                        bad.append(f"'{name} = {expr}' (game-object pointer)")
        if bad:
            self.add(sf, line, 'MT030',
                     f'{call} lambda captures {", ".join(bad)}')

    def is_game_ptr(self, sf, ident, line, allow_name=True):
        d = decl_type(sf, ident, line, CAPTURE_PTR_TYPES)
        if d is not None:
            t, is_ptr, _ = d
            return is_ptr and t in CAPTURE_PTR_TYPES
        mt = member_type(self.root, sf, ident)
        if mt is not None:
            return mt in CAPTURE_PTR_TYPES
        return allow_name and ident in CAPTURE_PTR_NAMES

    def check_deletes(self, sf, phase_end_bodies):
        text = sf.masked
        is_cpp = sf.relpath.endswith('.cpp')
        for m in delete_regex.finditer(text):
            if any(b[0] <= m.start() <= b[1] for b in phase_end_bodies):
                continue  # already deferred to the end of the phase
            expr = ' '.join(m.group(1).split())
            line = sf.line_of(m.start())
            t = None
            if expr == 'this':
                if not is_cpp:
                    continue
                cls = sf.enclosing_class(line)
                if cls in DELETE_TYPES:
                    self.add(sf, line, 'MT001', f"'delete this' in {cls} member function")
                continue
            cm = cast_delete_regex.match(expr)
            if cm:
                t = cm.group(1) or cm.group(2)
            elif ident_regex.match(expr):
                d = decl_type(sf, expr, line, DELETE_TYPES)
                if d is not None:
                    t = d[0] if d[1] else None
                    if t in DELETE_TYPES and d[2] is not None and not entered_world(sf, d[2], line):
                        continue  # allocated in this function and never handed to a map: plain cleanup
                else:
                    t = member_type(self.root, sf, expr)
                    func = sf.enclosing_function(line)
                    if func and func[1].startswith('~'):
                        continue  # owned member freed by the destructor of its (already freed) owner
            if t in DELETE_TYPES:
                self.add(sf, line, 'MT001', f"'delete {expr}' of a {t}")


# Calls that hand a freshly allocated object to a map, container or owner.
enter_world_regex = re.compile(
    r'\b(?:AddToMap|AddPlayerToMap|AddObjectToMap|AddToWorld|AddToGrid|AddWorldObject|AddPassenger|'
    r'AddGameObject|AddCreature|AddCorpse|SetMinion|SetPet|InsertNewItem|AddItem|StoreItem|_StoreItem|'
    r'EquipItem|AddAura|AddGroup|AddGuild|AddSession|AddInstanceSave|prepare)\s*\(')


def entered_world(sf, new_idx, line_no):
    """True if anything between the allocation and the delete may have published the object."""
    for idx in range(new_idx + 1, line_no - 1):
        for m in enter_world_regex.finditer(sf.masked_lines[idx]):
            # 'if (!map->AddToMap(obj))' is the failure path: the object was not added
            if not re.search(r'!\s*(?:[\w\[\]]+\s*(?:->|\.)\s*)*$', sf.masked_lines[idx][:m.start()]):
                return True
    return False


def apply_suppressions(checker, files_cache):
    kept = []
    for hit in checker.hits:
        relpath, line, rule = hit[0], hit[1], hit[2]
        lines = files_cache.get(relpath)
        if lines is None:
            try:
                with open(os.path.join(checker.root, relpath), 'r', encoding='utf-8', errors='replace') as f:
                    lines = f.read().split('\n')
            except OSError:
                lines = []
            files_cache[relpath] = lines
        suppressed = False
        for idx in (line - 1, line - 2):
            if 0 <= idx < len(lines):
                sm = suppress_regex.search(lines[idx])
                if sm and rule in re.findall(r'MT\d{3}', sm.group(1)):
                    suppressed = True
                    if not sm.group(2).strip():
                        checker.warnings.append(
                            (relpath, idx + 1, f'mt-check suppression for {rule} has no reason'))
                    break
        if not suppressed:
            kept.append(hit)
    checker.hits = kept


def baseline_key(hit):
    return f'{hit[2]}\t{hit[0]}\t{hit[4]}'


def load_baseline(path):
    """Baseline entries with their occurrence counts (an entry may be listed several times)."""
    entries = defaultdict(int)
    if os.path.isfile(path):
        with open(path, 'r', encoding='utf-8') as f:
            for line in f:
                line = line.rstrip('\r\n')
                if line and not line.startswith('#'):
                    entries[line] += 1
    return entries


def filter_baseline(hits, baseline, changed):
    """Drop baselined hits. A key seen more often than the baseline allows is reported:
    on changed lines when diffing (the new occurrences), else its last occurrences."""
    groups = defaultdict(list)
    for h in hits:
        groups[baseline_key(h)].append(h)
    reported = []
    for key, group in groups.items():
        excess = len(group) - baseline.get(key, 0)
        if excess <= 0:
            continue
        if changed is not None:
            on_changed = [h for h in group if changed[h[0]] is None or h[1] in changed[h[0]]]
            reported.extend(on_changed if on_changed else group[-excess:])
        else:
            reported.extend(group[-excess:])
    return sorted(reported, key=lambda h: (h[0], h[1], h[2]))


def display_path(root, relpath):
    full = os.path.normpath(os.path.join(root, relpath))
    try:
        rel = os.path.relpath(full)
    except ValueError:  # different drive on Windows
        rel = full
    return (full if rel.startswith('..') else rel).replace('\\', '/')


def main():
    parser = argparse.ArgumentParser(description='Map threading checker (quick regex tier).')
    parser.add_argument('--quick', action='store_true', help='run the regex tier (the only tier so far)')
    parser.add_argument('--base', default=DEFAULT_BASE, help=f'git ref to diff against (default {DEFAULT_BASE})')
    parser.add_argument('--all', action='store_true', help='scan every file under src/')
    parser.add_argument('--root', default=os.getcwd(), help='repository root (default: current directory)')
    parser.add_argument('--update-baseline', action='store_true',
                        help='rewrite the baseline from a full scan')
    args = parser.parse_args()

    root = os.path.abspath(args.root)
    if not os.path.isdir(os.path.join(root, 'src')):
        print(f'mt-check: no src/ directory under {root}', file=sys.stderr)
        return 2

    scan_all = args.all or args.update_baseline
    changed = None
    if not scan_all:
        if ref_exists(root, args.base):
            changed = changed_lines(root, args.base)
        if changed is None:
            print(f"mt-check: ref '{args.base}' not found, scanning all files", file=sys.stderr)
            scan_all = True

    if scan_all:
        files = all_source_files(root)
    else:
        files = sorted(p for p in changed if os.path.isfile(os.path.join(root, p)))

    checker = Checker(root)
    for relpath in files:
        checker.check_file(relpath)

    # Whole changed files are scanned so baseline occurrence counts stay comparable;
    # only hits on changed lines are reported (see filter_baseline).
    apply_suppressions(checker, {})
    if changed is not None:
        checker.warnings = [w for w in checker.warnings
                            if changed[w[0]] is None or w[1] in changed[w[0]]]
    checker.hits.sort(key=lambda h: (h[0], h[1], h[2]))

    baseline_path = os.path.join(root, BASELINE_REL)
    if args.update_baseline:
        keys = sorted(baseline_key(h) for h in checker.hits)
        os.makedirs(os.path.dirname(baseline_path), exist_ok=True)
        with open(baseline_path, 'w', encoding='utf-8', newline='\n') as f:
            f.write('# mt-check baseline: existing hits that are not reported.\n')
            f.write('# Format: RULE<TAB>path<TAB>normalized line text. Regenerate with\n')
            f.write('#   python apps/codestyle/mt-check.py --quick --all --update-baseline\n')
            for k in keys:
                f.write(k + '\n')
        counts = defaultdict(int)
        for h in checker.hits:
            counts[h[2]] += 1
        summary = ', '.join(f'{r}: {counts[r]}' for r in sorted(counts)) or 'no hits'
        print(f'mt-check: baseline written to {baseline_path} ({len(keys)} entries; {summary})')
        return 0

    reported = filter_baseline(checker.hits, load_baseline(baseline_path), changed)
    if changed is not None:
        # hits off the changed lines are pre-existing even when no baseline lists them
        reported = [h for h in reported if changed[h[0]] is None or h[1] in changed[h[0]]]

    for relpath, line, msg in checker.warnings:
        print(f'{display_path(root, relpath)}:{line}: warning: {msg}')
    for relpath, line, rule, message, _ in reported:
        print(f'{display_path(root, relpath)}:{line}: {rule} {message}. Hint: {HINTS[rule]}.')

    scope = 'all files' if scan_all else f'changes since {args.base}'
    if reported:
        print(f'mt-check: {len(reported)} issue(s) in {len(files)} file(s) ({scope}); '
              f'suppress a reviewed hit with "// mt-check: allow MTxxx <reason>"')
        return 1
    print(f'mt-check: no new issues in {len(files)} file(s) ({scope})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
