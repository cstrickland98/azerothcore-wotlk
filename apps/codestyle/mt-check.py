#!/usr/bin/env python3
"""Map threading checker.

Flags patterns that are unsafe when a map is updated by several threads at once. The rules
are described in doc/MapThreading.md. Two tiers:

  --quick  A regex / line-scan tier. Runs inside codestyle-cpp.py, on Windows, without a
           build. Heuristic: it aims for few false positives and accepts misses.
  --full   A libclang tier over compile_commands.json (-p <build dir>). It uses real types,
           so it finds what the regex tier cannot see (deletes through any expression,
           captures of any pointer to a game-object type). Runs on the Linux box.

Rules (Q = quick tier, F = full tier):

  MT001 Q F  'delete' of a game-object type (WorldObject family, Item, Aura,
             Spell, Group, ...) outside DeferDelete.
  MT002 Q    A destructor of a game-object type reaches another game object (a call or a
             write through a pointer to another game object, an accessor such as GetOwner(),
             or an ObjectAccessor lookup). That work belongs in the unlink step.
  MT010 Q    A container or raw game-object pointer member in a game-object class, Map,
             Group, Guild, CreatureGroup, a singleton or a module manager, unless it is
             Synchronized<T>, owner-only (ACORE_ASSERT_OWNED in a function using it), or
             declared with a protection tag (ProtectionTags.h: ACORE_OWNER_ONLY,
             ACORE_LINK_LOCKED, ACORE_WORLD_THREAD_ONLY, ACORE_SERIAL_ONLY).
  MT020 Q    A mutable static: a non-const static local, namespace-scope variable or static
             data member, or a 'mutable' member of a shared template (ItemTemplate, SpellInfo,
             CreatureTemplate, ...). Existing ones are listed in mt-statics.baseline.
  MT030 Q F  A deferred, event or DB-callback lambda capturing 'this' into another object's
             queue, capturing by reference, or capturing a game-object pointer.
  MT031 Q F  ObjectAccessor:: lookups inside a deferred lambda body.
  MT050 Q    A call to a WorldSession::Handle* packet handler outside
             src/server/game/Handlers and outside RunInSerialLane.
  MT060 Q    An entry of the map-threading allowlist (MapThreadingAllowlist.*) without a
             reason, evidence (stress:<commit>:<summary>, an existing test name, or
             review:<reason>) or certified commit.
  MT061 Q    A certified allowlist row whose code changed since it was read: the hash of its
             anchor (SmartAI case block, script class, hook callers, extra anchors) no longer
             matches apps/codestyle/mt-certs.lock. Checks every row on every run, not only
             changed lines. See mt_certs.py.
  MT070 Q    Reaching another bot's PlayerbotAI (GET_PLAYERBOT_AI(x) / GetPlayerbotAI(x) with
             x other than the bot itself) outside the bot view or PostToBot (module).
  MT080 Q    Map-threading API (RunOnOwner, CanChange, AtPassEnd, MapThreading::, ...)
             used under src/server/scripts.
  MT090 Q    A walk of a group's member list (GetFirstMember / GetMemberSlots) without the
             group lock (GetLock() or LockedMembers() in the same function).
  MT100 -    A non-const call through a non-'this' game-object pointer in code reachable from
             a colour pass. Needs constness and a call graph: not in the quick tier, and the
             full tier only has a placeholder for it (see FullChecker).

Suppress a hit with a comment on the same line or the line directly above:
    // mt-check: allow MT030 <reason>
A reason is required.

Usage:
    python apps/codestyle/mt-check.py --quick [--base REF] [--all] [--root DIR] [--update-baseline]
    python apps/codestyle/mt-check.py --full -p BUILD_DIR [--base REF] [--all] [--root DIR]
    python apps/codestyle/mt-check.py --certs [--root DIR] [--bootstrap [--force] | --show KEY |
                                      --recertify KEY... | --since REF]

By default only lines added or changed relative to REF (git diff REF, working tree included)
are checked, plus untracked files under src/. Hits listed in the baselines are not reported:
<root>/apps/codestyle/mt-statics.baseline (MT020) and mt-check.baseline (every other rule)
for the quick tier, mt-check.full.baseline for the full tier. --update-baseline rewrites them
from a full scan, leaving out hits on lines changed since REF (new code is fixed or
suppressed with a reason, not baselined; --baseline-changed-lines includes them).
Exit code 1 if any non-baselined hit remains, 2 on a usage or environment error.
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
from collections import defaultdict

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mt_certs  # noqa: E402 (next to this file)

DEFAULT_BASE = 'intramap-v2-start'
BASELINE_REL = os.path.join('apps', 'codestyle', 'mt-check.baseline')
STATICS_BASELINE_REL = os.path.join('apps', 'codestyle', 'mt-statics.baseline')
FULL_BASELINE_REL = os.path.join('apps', 'codestyle', 'mt-check.full.baseline')
STATICS_RULES = ('MT020',)
SOURCE_EXTS = ('.cpp', '.h')
LOOKBACK_LINES = 60
# Core repository root (this script lives in <core>/apps/codestyle); used for core headers
# when --root is a module checkout.
CORE_ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
# Paths (relative to --root, posix) where MT001 is not reported: scripts delete
# objects that never entered the world.
MT001_EXEMPT_PREFIXES = ('src/server/scripts/',)
# Paths not checked at all: separate processes without maps.
EXEMPT_PREFIXES = ('src/server/apps/authserver/', 'src/tools/')
SCRIPTS_PREFIX = 'src/server/scripts/'
HANDLERS_PREFIX = 'src/server/game/Handlers/'

WORLD_OBJECT_TYPES = {
    'WorldObject', 'Unit', 'Creature', 'Player', 'Pet', 'TempSummon', 'Minion', 'Guardian',
    'Totem', 'Puppet', 'GameObject', 'Transport', 'MotionTransport', 'StaticTransport',
    'DynamicObject', 'Corpse', 'Item', 'Bag',
}
MAP_TYPES = {'Map', 'InstanceMap', 'BattlegroundMap'}
# Types that must not be deleted directly.
DELETE_TYPES = WORLD_OBJECT_TYPES | MAP_TYPES | {
    'Aura', 'UnitAura', 'DynObjAura', 'AuraApplication', 'Spell', 'Group', 'Guild',
    'InstanceSave', 'Vehicle', 'GameObjectModel', 'WorldSession',
}
# Pointer types that must not be captured by a deferred lambda.
CAPTURE_PTR_TYPES = WORLD_OBJECT_TYPES | {
    'Aura', 'UnitAura', 'DynObjAura', 'AuraApplication', 'Spell', 'Group', 'Vehicle',
}
# Capture names treated as game-object pointers when no declaration is found nearby.
CAPTURE_PTR_NAMES = {'player', 'bot', 'creature', 'unit', 'caster', 'victim', 'me', 'gameObject', 'go'}
# Classes whose 'this' is the map (or its manager) itself; the deferred queues belong to them.
MAP_CLASSES = MAP_TYPES | {'MapMgr'}

# MT002: objects a destructor must not reach (its own private sub-objects are fine).
MT002_REACH_TYPES = WORLD_OBJECT_TYPES | MAP_TYPES | {
    'Group', 'Guild', 'Battleground', 'InstanceSave', 'Vehicle', 'WorldSession',
}
# Items in a player's slots and bags are the owner's private sub-objects, freed with their owner.
ITEM_OWNERS = {'Player', 'Bag'}
# Accessors (called on 'this') that return another game object.
MT002_ACCESSORS = {
    'GetCaster', 'GetOwner', 'GetUnitOwner', 'GetCharmer', 'GetCharmerOrOwner', 'GetVictim',
    'GetMap', 'GetGroup', 'GetBattleground', 'GetPlayer', 'GetBase', 'GetTransport',
    'GetVehicleBase', 'GetSummoner', 'GetOriginalCaster', 'GetTarget', 'GetSpellModOwner',
    'GetCharmerOrOwnerPlayerOrPlayerItself', 'GetAffectingPlayer', 'GetOwnerUnit',
}

# MT010: classes whose new members must be owner-only or Synchronized.
MT010_CLASSES = WORLD_OBJECT_TYPES | MAP_TYPES | {'Object', 'Group', 'Guild', 'CreatureGroup'}
MT010_PTR_TYPES = CAPTURE_PTR_TYPES | MAP_TYPES | {'Guild', 'WorldSession'}
STD_CONTAINERS = ('vector', 'list', 'deque', 'forward_list', 'map', 'multimap', 'set', 'multiset',
                  'unordered_map', 'unordered_multimap', 'unordered_set', 'unordered_multiset',
                  'queue', 'priority_queue', 'stack')
# MT010: protection tags (src/common/Threading/ProtectionTags.h) that declare how a member stays safe
protection_tag_regex = re.compile(r'ACORE_(?:OWNER_ONLY|LINK_LOCKED|WORLD_THREAD_ONLY|SERIAL_ONLY)')
std_container_regex = re.compile(r'^(?:std\s*::\s*)(?:' + '|'.join(STD_CONTAINERS) + r')\s*<')
# Container aliases used across the code base, besides the ones found by alias_names().
KNOWN_CONTAINER_ALIASES = {'GuidSet', 'GuidList', 'GuidVector', 'GuidUnorderedSet', 'GuidDeque'}

# MT020: shared templates whose 'mutable' members count as statics.
TEMPLATE_CLASSES = {'ItemTemplate', 'SpellInfo', 'SpellEffectInfo', 'CreatureTemplate',
                    'GameObjectTemplate', 'Quest', 'CreatureData', 'GameObjectData'}
# Types that synchronise themselves; a static or member of these is not a finding.
sync_type_regex = re.compile(
    r'\b(?:mutex|recursive_mutex|shared_mutex|timed_mutex|recursive_timed_mutex|shared_timed_mutex|'
    r'atomic\w*|once_flag|condition_variable\w*|SpinLock|LockedQueue|ProducerConsumerQueue)\b'
    r'|\bSynchronized\s*<|\bthread_local\b')

DEFERRED_CALLS = ('RunOnOwner', 'AtPassEnd', 'AtTickEnd')
PASS_END_CALLS = ('AtPassEnd', 'AtTickEnd')
ASYNC_CALLS = DEFERRED_CALLS + ('AddEvent', 'AddCallback', 'WithCallback', 'WithPreparedCallback',
                                 'WithChainingCallback', 'WithChainingPreparedCallback')

# MT080: the map-threading API, which scripts must not use.
THREADING_API = ('RunOnOwner', 'CanChange', 'AtPassEnd', 'AtTickEnd', 'InColourPass', 'IsPositionWritable',
                 'CanReadContainers', 'RunInSerialLane', 'ACORE_ASSERT_OWNED', 'UpdatesInColourPasses',
                 'GetPassScratch', 'FindObjectForDeferredOp', r'GetPublished\w*')
threading_api_regex = re.compile(r'\b(' + '|'.join(THREADING_API) + r')\b|\b(MapThreading)\s*::')
threading_include_regex = re.compile(r'^[ \t]*#[ \t]*include[ \t]*["<](MapThreading\w*\.h)[">]', re.MULTILINE)

# MT060: allowlist files and evidence forms.
allowlist_file_regex = re.compile(r'(?:^|/)\w*ThreadingAllowlist\w*\.(?:h|cpp)$')
commit_regex = re.compile(r'^[0-9a-f]{7,40}$')
stress_evidence_regex = re.compile(r'^stress:[0-9a-f]{7,40}:\s*\S')
review_evidence_regex = re.compile(r'^review:\s*\S')
test_evidence_regex = re.compile(r'^(?:test:)?\s*([A-Za-z_]\w*)\s*(?:\.|::|/)\s*([A-Za-z_]\w*)$')

# MT070: arguments that name the bot itself.
OWN_BOT_ARGS = {'bot', 'this', 'GetBot()', 'botAI->GetBot()', 'ai->GetBot()', 'this->bot', 'm_bot', '_bot'}

HINTS = {
    'MT001': 'free game objects through deferred deletion (DeferDelete) instead of delete',
    'MT002': 'move work on other objects into the unlink step; destructors touch only '
             'their own memory and private sub-objects',
    'MT010': 'make the member Acore::Synchronized<T>, or owner-only with ACORE_ASSERT_OWNED(this) in '
             'its mutators, or declare how it stays safe with a ProtectionTags.h tag',
    'MT020': 'use Acore::Synchronized<T>, write it only on the world thread outside map updates '
             '(asserted), or move it into an object (in scripts: move it into your AI class)',
    'MT030': 'capture values and ObjectGuids instead of pointers/this/references; '
             'resolve them when the lambda runs',
    'MT031': 'resolve GUIDs with Map::FindObjectForDeferredOp or use the object passed to the lambda',
    'MT050': 'queue the packet for the session (or wrap the call in RunInSerialLane) instead of '
             'calling the handler directly',
    'MT060': 'give every allowlist entry a reason, evidence (stress:<commit>:<summary>, a test name, '
             'or review:<reason>) and the commit it was certified at',
    'MT061': 'read the change (mt-check.py --certs --show KEY); if the claim still holds, --certs --recertify '
             'KEY, else fix the code or mark the row UNCERTIFIED',
    'MT070': "read other bots through the bot view, or send them work with PostToBot",
    'MT080': 'scripts do not use the map-threading API (queues, pass state, published reads); the core handles '
             'ownership for them: move the logic into a core helper',
    'MT090': 'walk group members through LockedMembers(), or under group->GetLock()',
    'MT100': 'change other objects through RunOnOwner',
}

# Same masking as codestyle-cpp.py: raw strings, comments, string and char literals.
literal_or_comment_regex = re.compile(
    r'R"([^()\\ \t\r\n]{0,16})\(.*?\)\1"'
    r'|//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'', re.DOTALL)
preprocessor_regex = re.compile(r'^[ \t]*#(?:[^\n]*\\\n)*[^\n]*', re.MULTILINE)
string_literal_regex = re.compile(r'"((?:\\.|[^"\\])*)"')


def blank(m):
    return re.sub(r'\S', ' ', m.group())


def blank_non_code(text):
    return literal_or_comment_regex.sub(blank, text)


delete_regex = re.compile(r'\bdelete\s+(?!\[)([^;]+?)\s*;')
cast_delete_regex = re.compile(
    r'^(?:(?:static|dynamic|reinterpret)_cast\s*<\s*(?:\w+::)*(\w+)\s*(?:const\s*)?\*\s*>'
    r'|\(\s*(?:\w+::)*(\w+)\s*\*\s*\))')
ident_regex = re.compile(r'^[A-Za-z_]\w*$')
async_call_regex = re.compile(r'(?:(\b\w+)\s*(?:\.|->)\s*)?\b(' + '|'.join(ASYNC_CALLS) + r')\s*\(')
func_def_regex = re.compile(r'(\w+)::(~?\w+)\s*\(')
suppress_regex = re.compile(r'mt-check:\s*allow\s+((?:MT\d{3}[\s,]*)+)(.*)')
destructor_regex = re.compile(r'(?:\b(\w+)\s*::\s*)?~\s*(\w+)\s*\(\s*(?:void\s*)?\)')
group_walk_regex = re.compile(r'(?:->|\.)\s*(GetFirstMember|GetMemberSlots)\s*\(\s*\)')
group_lock_regex = re.compile(r'\bGetLock\s*\(|\bLockedMembers\s*\(')
bot_ai_regex = re.compile(r'\b(GET_PLAYERBOT_AI|GetPlayerbotAI)\s*\(')
handler_call_regex = re.compile(r'(->|\.)\s*(Handle\w+)\s*\(')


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


def on_changed_line(changed, relpath, line):
    if changed is None:
        return True
    lines = changed.get(relpath, set())
    return lines is None or line in lines


# ---------------------------------------------------------------------------------------------
# Source model
# ---------------------------------------------------------------------------------------------

class Stmt:
    """A ';'-terminated statement or declaration, with the kind of scope it sits in."""
    __slots__ = ('start', 'end', 'ctx', 'cls', 'cls_id', 'func_open')

    def __init__(self, start, end, ctx, cls, cls_id, func_open):
        # func_open: offset of the '{' of the outermost enclosing function body, or None
        self.start, self.end, self.ctx, self.cls, self.cls_id, self.func_open = start, end, ctx, cls, cls_id, func_open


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
        for m in re.finditer('\n', self.raw):
            self.line_starts.append(m.end())
        self._code = None
        self._stmts = None

    @property
    def code(self):
        """Masked text with preprocessor directives blanked as well."""
        if self._code is None:
            self._code = preprocessor_regex.sub(blank, self.masked)
        return self._code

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

    def function_start_line(self, line_no, limit=400):
        """0-based index of the line opening the function body around line_no (a 0-column '{',
        or the line after the previous 0-column '}'); bounded by limit lines."""
        lo = max(0, line_no - 1 - limit)
        for idx in range(line_no - 2, lo - 1, -1):
            text = self.masked_lines[idx]
            if text.startswith('{'):
                return idx
            if text.startswith('}'):
                return idx + 1
        return lo

    def statements(self):
        if self._stmts is None:
            self._stmts = scan_statements(self.code)
        return self._stmts


_delim_regex = re.compile(r'[(){};]')
_template_head_regex = re.compile(r'^template\s*<.*?>\s*(?=(?:class|struct|union)\b)', re.DOTALL)
_class_head_regex = re.compile(r'^(?:typedef\s+)?(class|struct|union)\b(.*)$', re.DOTALL)


def classify_brace(header, outer_kind):
    """Kind and name of the block opened by '{' after header (statement text since the last
    ';', '{' or '}' at the same level): namespace, class, enum, init or func."""
    h = ' '.join(header.split())
    h = re.sub(r'^(?:(?:public|private|protected)\s*:\s*)+', '', h)
    if outer_kind == 'init':
        return 'init', None
    if not h:
        return ('func' if outer_kind == 'func' else 'init'), None
    if re.search(r'\bnamespace\b', h) or h == 'extern':
        return 'namespace', None
    if re.search(r'\benum\b', h):
        return 'enum', None
    t = _template_head_regex.sub('', h)
    m = _class_head_regex.match(t)
    if m and ')' not in re.sub(r'<[^<>]*>', '', m.group(2)):
        head = re.split(r'(?<!:):(?!:)', m.group(2))[0]
        names = [w for w in re.findall(r'[A-Za-z_]\w*', re.sub(r'<.*>', '', head))
                 if w not in ('final', 'alignas') and not re.match(r'^[A-Z][A-Z0-9_]+$', w)]
        return 'class', (names[-1] if names else None)
    if h.endswith('=') or h.endswith(',') or re.search(r'\breturn$', h):
        return 'init', None
    if ')' in h or ']' in h or re.search(r'\b(?:else|do|try)$', h):
        return 'func', None
    if re.match(r'^[\w:<>,\s*&]+$', h):
        return 'init', None  # Type name{...}
    return 'func', None


def scan_statements(code):
    """Split code into statements, tracking namespace / class / function scopes."""
    stmts = []
    # stack entries: [kind, name, outer_seg_start, outer_paren, inline, open_pos]
    stack = []
    seg_start = 0
    paren = 0
    ctx, cls, cls_id, func_open = 'namespace', None, None, None

    def context():
        c, n, cid, f = 'namespace', None, None, None
        for e in stack:
            if e[0] == 'func':
                f = e[5]
                break
        for e in reversed(stack):
            if e[0] in ('class', 'func', 'namespace', 'enum', 'init'):
                c = e[0]
                if c == 'class':
                    n, cid = e[1], e[5]
                break
        return c, n, cid, f

    for m in _delim_regex.finditer(code):
        c = m.group()
        i = m.start()
        if c == '(':
            paren += 1
        elif c == ')':
            paren = max(0, paren - 1)
        elif c == ';':
            if paren == 0:
                stmts.append(Stmt(seg_start, i, ctx, cls, cls_id, func_open))
                seg_start = i + 1
        elif c == '{':
            if paren > 0:
                kind, name = 'func', None  # lambda body or braced list inside an expression
                inline = True
            else:
                kind, name = classify_brace(code[seg_start:i], ctx)
                inline = kind == 'init'
            stack.append([kind, name, seg_start, paren, inline, i])
            paren = 0
            seg_start = i + 1
            ctx, cls, cls_id, func_open = context()
        else:  # '}'
            if stack:
                e = stack.pop()
                paren = e[3]
                seg_start = e[2] if e[4] else i + 1
            else:
                seg_start = i + 1
            ctx, cls, cls_id, func_open = context()
    return stmts


def normalize(text):
    return ' '.join(text.split())


def strip_templates(s):
    prev = None
    while prev != s:
        prev = s
        s = re.sub(r'<[^<>]*>', '', s)
    return s


def cut_initializer(s):
    """Text before the first top-level '=' or '{' (default member initializers, globals)."""
    depth = 0
    for i, c in enumerate(s):
        if c in '(<[':
            depth += 1
        elif c in ')>]':
            depth = max(0, depth - 1)
        elif depth == 0 and c in '={':
            return s[:i]
    return s


def split_top_level_commas(s):
    parts, depth, cur = [], 0, []
    for c in s:
        if c in '(<[{':
            depth += 1
        elif c in ')>]}':
            depth = max(0, depth - 1)
        if c == ',' and depth == 0:
            parts.append(''.join(cur))
            cur = []
        else:
            cur.append(c)
    parts.append(''.join(cur))
    return parts


DECL_QUALS = {'static', 'mutable', 'inline', 'const', 'constexpr', 'consteval', 'constinit', 'volatile',
              'thread_local', 'extern', 'register'}
NOT_DECL_START = re.compile(r'^(?:typedef|using|friend|template|static_assert|enum|class|struct|union|namespace|'
                            r'return|goto|case|default|break|continue|throw|delete|co_return|explicit|virtual|'
                            r'operator|public|private|protected|if|else|for|while|do|switch|new)\b')
KEYWORDS = {'const', 'override', 'final', 'noexcept', 'default', 'delete', 'this', 'operator', 'return',
            'true', 'false', 'nullptr', 'void', 'int', 'bool', 'char', 'float', 'double', 'long', 'short',
            'unsigned', 'signed', 'auto'}


def parse_decl(text):
    """Parse a variable / member declaration statement. Returns (quals, type, name) or None."""
    s = normalize(text)
    s = re.sub(r'^(?:(?:public|private|protected)\s*:\s*)+', '', s)
    s = re.sub(r'^(?:\[\[.*?\]\]\s*)+', '', s)
    if not s or NOT_DECL_START.match(s) or re.search(r'\boperator\b', s):
        return None
    decl = cut_initializer(s).strip()
    if not decl or '(' in strip_templates(decl):
        return None
    first = split_top_level_commas(decl)[0].strip()
    if len(first) > 400:
        return None
    m = re.match(r'^(?P<type>.*?)(?P<name>[A-Za-z_]\w*)\s*(?:\[[^\]]*\]\s*)*(?::\s*\w+\s*)?$', first, re.DOTALL)
    if not m:
        return None
    name = m.group('name')
    type_text = m.group('type').strip()
    if name in KEYWORDS or name in DECL_QUALS or not re.search(r'[A-Za-z_]', type_text):
        return None
    if '::' in type_text and type_text.rstrip().endswith('::'):
        return None  # 'Foo::bar' out-of-class definition
    quals = set()
    while True:
        qm = re.match(r'^(\w+)\s+', type_text)
        if qm and qm.group(1) in DECL_QUALS:
            quals.add(qm.group(1))
            type_text = type_text[qm.end():]
        else:
            break
    if not re.search(r'[A-Za-z_]', type_text) or type_text.strip() in DECL_QUALS:
        return None
    return quals, type_text.strip(), name


def decl_type(sf, ident, line_no, types, min_idx=None):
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
    if min_idx is not None:
        lo = max(lo, min_idx)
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


def cached_source(root, fullpath):
    if fullpath not in _header_cache:
        try:
            _header_cache[fullpath] = SourceFile(root, os.path.relpath(fullpath, root))
        except (OSError, ValueError):
            _header_cache[fullpath] = None
    return _header_cache[fullpath]


def member_type(root, sf, ident):
    """Type of a pointer member declared in the same-stem header (or this header)."""
    stem, ext = os.path.splitext(sf.fullpath)
    candidates = [sf] if ext == '.h' else []
    hpath = stem + '.h'
    if ext != '.h' and os.path.isfile(hpath):
        h = cached_source(root, hpath)
        if h is not None:
            candidates.append(h)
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


def call_ranges(sf, name):
    """(open, close) offsets of the argument lists of every call to name."""
    out = []
    for m in re.finditer(r'\b' + name + r'\s*\(', sf.masked):
        close = match_close(sf.masked, m.end() - 1, '(', ')')
        if close != -1:
            out.append((m.end() - 1, close))
    return out


def in_ranges(ranges, pos):
    return any(a <= pos <= b for a, b in ranges)


# Value types that are passed by value or const reference; passing one is not a write.
VALUE_TYPE_REGEX = re.compile(r'^(?:static\s+)?(?:Position|WorldLocation|G3D::Vector3|Milliseconds|Seconds|float|'
                              r'double|bool|char|u?int(?:8|16|32|64)?|size_t|time_t|[A-Z]\w*Pos(?:ition)?)\s*$')
# Unit tests run on one thread; their statics are not shared game state.
MT020_EXEMPT_PREFIXES = ('src/test/',)
SINGLETON_NAMES = {'instance', '_instance', 'sInstance', 'm_instance'}
# Member functions that do not change their object (calls of anything else count as a write).
CONST_METHODS = (r'size|empty|find|count|contains|begin|end|cbegin|cend|rbegin|rend|crbegin|crend|at|c_str|data|'
                 r'length|front|back|lower_bound|upper_bound|equal_range|max_size|capacity|substr|compare|'
                 r'str|value|has_value|get|load|test|any|none|all|Get\w*|Is\w*|Has\w*|Can\w*|LookupEntry|'
                 r'GetNumRows|AssertEntry|HasEntry|ToString|lock|unlock|try_lock|wait|notify_one|notify_all')
NOT_WRITE_CALLERS = {'if', 'while', 'switch', 'sizeof', 'return', 'for', 'alignof', 'decltype', 'catch',
                     'static_assert', 'typeid', 'noexcept',
                     # functions that take their container by const reference
                     'SelectRandomContainerElement', 'SelectRandomWeightedContainerElement', 'find', 'find_if',
                     'count', 'count_if', 'any_of', 'all_of', 'none_of', 'size', 'begin', 'end', 'cbegin', 'cend',
                     'distance', 'equal', 'min_element', 'max_element', 'accumulate', 'Contains', 'format',
                     'Format', 'StringFormat', 'ASSERT', 'ABORT_MSG', 'TC_LOG_ERROR'}
DECL_KEYWORDS = {'return', 'else', 'do', 'case', 'co_return', 'delete', 'throw', 'new', 'goto', 'not', 'and', 'or'}
_IDX = r'(?:\s*\[[^\]\n]*\])*'
_after_assign = re.compile(_IDX + r'(?:\s*(?:\.|->)\s*\w+' + _IDX + r')*\s*(?:[-+*/%&|^]|<<|>>)?=(?!=)')
_after_incdec = re.compile(_IDX + r'\s*(?:\+\+|--)')
_after_call = re.compile(_IDX + r'\s*(?:\.|->)\s*(\w+)\s*(?:<[^;()]*>)?\s*\(')
_after_arg = re.compile(_IDX + r'\s*[,)]')
_const_method = re.compile(r'^(?:' + CONST_METHODS + r')$')
_qualifier_tail = re.compile(r'(?:\w+\s*::\s*)+$')
_decl_before = re.compile(r'(?:^|[;{}(,])\s*(?:[\w:<>,]+[\s*&]+)+$')


def enclosing_callee(pre):
    """Name of the function whose argument list is open at the end of pre, or None (a braced
    list, or no call within reach)."""
    depth = 0
    for i in range(len(pre) - 1, -1, -1):
        c = pre[i]
        if c in ')]':
            depth += 1
        elif c in '([':
            if depth == 0:
                if c == '[':
                    return None
                m = re.search(r'(\w+)\s*(?:<[^<>;()]*>)?\s*$', pre[:i])
                return m.group(1) if m else None
            depth -= 1
        elif c in '{};' and depth == 0:
            return None
    return None


def written_at_runtime(text, name, by_arg=True):
    """True if text (code after the declaration) may write the variable name: an assignment
    (not a declaration of the same name), ++/--, a call of a member that is not a known const
    accessor, its address taken, or (by_arg) the variable passed to a function, possibly by
    reference. by_arg is off for value types (positions, numbers), which scripts pass by value or
    const reference."""
    if name not in text:
        return False
    for m in re.finditer(r'\b' + re.escape(name) + r'\b', text):
        pre = text[max(0, m.start() - 200):m.start()]
        pre = _qualifier_tail.sub('', pre)
        pre_s = pre.rstrip()
        if pre_s.endswith(('.', '->')):
            continue  # a member of another object with the same name
        after = text[m.end():m.end() + 300]
        if _after_assign.match(after):
            line_part = pre[pre.rfind('\n') + 1:]
            if re.search(r'[\w>*&]\s+$|[*&]$', line_part) and _decl_before.search(line_part):
                last = re.search(r'(\w+)[\s*&]*$', line_part)
                if last is None or last.group(1) not in DECL_KEYWORDS:
                    continue  # 'Type name = ...': a definition, or a local shadowing the name
            return True
        if pre_s.endswith(('++', '--')) or _after_incdec.match(after):
            return True
        cm = _after_call.match(after)
        if cm and not _const_method.match(cm.group(1)):
            return True
        if re.search(r'(?:[(,=]|\breturn)\s*&$', pre_s) and not after.lstrip().startswith('('):
            return True
        if re.search(r'&\s*(?:\w+|\[[^\]]*\])\s*[=:]$', pre_s) and \
                not re.search(r'\bconst\s*&\s*(?:\w+|\[[^\]]*\])\s*[=:]$', pre_s):
            return True  # bound to a non-const reference: 'T& x = name[...]', 'for (auto& x : name)'
        if by_arg and _after_arg.match(after) and pre_s.endswith((',', '(')):
            callee = enclosing_callee(pre_s)
            if callee and callee not in NOT_WRITE_CALLERS and not callee.startswith('LOG_'):
                return True
    return False


_type_words = {'void', 'bool', 'char', 'int', 'short', 'long', 'float', 'double', 'unsigned', 'signed', 'auto',
               'size_t', 'std', 'string', 'ObjectGuid'}


def parse_direct_init(text):
    """'Type name(arg, ...);' at namespace scope whose arguments are plain identifiers or
    literals (a function declaration would name parameter types): (quals, type, name)."""
    s = normalize(text)
    if NOT_DECL_START.match(s) or re.search(r'\boperator\b', s):
        return None
    if len(s) > 300 or not s.endswith(')') or s.count('(') != 1:
        return None
    head, args = s[:-1].split('(')
    m = re.match(r'^(?P<type>[\w:\s<>,*&]*?[\w>*&])\s*\b(?P<name>[A-Za-z_]\w*)\s*$', head)
    if not m or not args.strip():
        return None
    for part in args.split(','):
        part = part.strip()
        if part and not re.match(r'^(?:[A-Za-z_]\w*|[\d.][\w.]*)$', part):
            return None
        if part in _type_words or re.match(r'^u?int\d+$', part):
            return None
    quals = set()
    type_text = m.group('type').strip()
    while True:
        qm = re.match(r'^(\w+)\s+', type_text)
        if qm and qm.group(1) in DECL_QUALS:
            quals.add(qm.group(1))
            type_text = type_text[qm.end():]
        else:
            break
    if not type_text or type_text in DECL_QUALS or m.group('name') in KEYWORDS:
        return None
    return quals, type_text, m.group('name')


# ---------------------------------------------------------------------------------------------
# Repository-wide lookups (computed once, lazily)
# ---------------------------------------------------------------------------------------------

class RepoInfo:
    def __init__(self, root):
        self.root = root
        self.is_module = not os.path.isdir(os.path.join(root, 'src', 'server'))
        self._handlers = None
        self._aliases = None
        self._tests = None

    def core_file(self, rel):
        for base in (self.root, CORE_ROOT):
            path = os.path.join(base, rel)
            if os.path.isfile(path):
                return path
        return None

    def session_handlers(self):
        """Names of WorldSession::Handle* member functions (from WorldSession.h)."""
        if self._handlers is None:
            self._handlers = set()
            path = self.core_file(os.path.join('src', 'server', 'game', 'Server', 'WorldSession.h'))
            if path:
                with open(path, 'r', encoding='utf-8', errors='replace') as f:
                    text = blank_non_code(f.read())
                self._handlers = set(re.findall(r'\b(Handle\w+)\s*\(', text))
        return self._handlers

    def container_aliases(self):
        """typedef / using names of std containers declared in headers of the core and this repo."""
        if self._aliases is None:
            names = set(KNOWN_CONTAINER_ALIASES)
            alt = '|'.join(STD_CONTAINERS)
            regexes = (re.compile(r'\btypedef\s+std\s*::\s*(?:' + alt + r')\s*<[^;]*>\s*(\w+)\s*;'),
                       re.compile(r'\busing\s+(\w+)\s*=\s*std\s*::\s*(?:' + alt + r')\s*<'))
            roots = {self.root, CORE_ROOT}
            for base in roots:
                for dirpath, _, files in os.walk(os.path.join(base, 'src')):
                    for name in files:
                        if not name.endswith('.h'):
                            continue
                        try:
                            with open(os.path.join(dirpath, name), 'r', encoding='utf-8', errors='replace') as f:
                                text = f.read()
                        except OSError:
                            continue
                        if 'std' not in text:
                            continue
                        for r in regexes:
                            names.update(r.findall(text))
            self._aliases = names
        return self._aliases

    def test_names(self):
        """{(suite, name)} of gtest cases under src/test (this repo and the core)."""
        if self._tests is None:
            self._tests = set()
            r = re.compile(r'\bTEST(?:_F|_P)?\s*\(\s*(\w+)\s*,\s*(\w+)\s*\)')
            for base in {self.root, CORE_ROOT}:
                for dirpath, _, files in os.walk(os.path.join(base, 'src', 'test')):
                    for name in files:
                        if is_source(name):
                            try:
                                with open(os.path.join(dirpath, name), 'r', encoding='utf-8',
                                          errors='replace') as f:
                                    self._tests.update(r.findall(f.read()))
                            except OSError:
                                pass
        return self._tests


# ---------------------------------------------------------------------------------------------
# Quick tier
# ---------------------------------------------------------------------------------------------

class Checker:
    def __init__(self, root):
        self.root = root
        self.repo = RepoInfo(root)
        self.hits = []          # (relpath, line, rule, message, normalized text)
        self.warnings = []      # (relpath, line, message)
        self._seen = set()

    def add(self, sf, line, rule, message):
        key = (sf.relpath, line, rule, message)
        if key in self._seen:
            return
        self._seen.add(key)
        self.hits.append((sf.relpath, line, rule, message,
                          ' '.join(sf.raw_lines[line - 1].split())))

    def check_file(self, relpath):
        if relpath.startswith(EXEMPT_PREFIXES):
            return
        try:
            sf = SourceFile(self.root, relpath)
        except OSError:
            return
        text = sf.masked
        has_delete = 'delete' in text
        has_async = any(c in text for c in ASYNC_CALLS)

        pass_end_bodies = []
        if has_async:
            self.check_lambdas(sf, pass_end_bodies)
        if has_delete and not relpath.startswith(MT001_EXEMPT_PREFIXES):
            self.check_deletes(sf, pass_end_bodies)
        if '~' in text:
            self.check_destructors(sf)
        self.check_declarations(sf)
        if 'Handle' in text and not relpath.startswith(HANDLERS_PREFIX):
            self.check_handler_calls(sf)
        if allowlist_file_regex.search(relpath):
            self.check_allowlist(sf)
        if 'PLAYERBOT_AI' in text or 'GetPlayerbotAI' in text:
            self.check_bot_ai(sf)
        if relpath.startswith(SCRIPTS_PREFIX):
            self.check_scripts_api(sf)
        if 'GetFirstMember' in text or 'GetMemberSlots' in text:
            self.check_group_walks(sf)

    # MT030 / MT031 -------------------------------------------------------------------------

    def check_lambdas(self, sf, pass_end_bodies):
        text = sf.masked
        seen = set()
        for m in async_call_regex.finditer(text):
            receiver, call = m.group(1), m.group(2)
            found = find_lambda(sf, m.end() - 1)
            if not found:
                continue
            cap_start, cap_end = found
            body = lambda_body(sf, cap_end)
            if call in PASS_END_CALLS and body:
                pass_end_bodies.append(body)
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

    # MT001 ---------------------------------------------------------------------------------

    def check_deletes(self, sf, pass_end_bodies):
        text = sf.masked
        is_cpp = sf.relpath.endswith('.cpp')
        for m in delete_regex.finditer(text):
            if any(b[0] <= m.start() <= b[1] for b in pass_end_bodies):
                continue  # already deferred to the end of the pass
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

    # MT002 ---------------------------------------------------------------------------------

    def check_destructors(self, sf):
        """Destructor bodies of game-object types: calls or writes through a pointer to another
        game object (typed by a nearby declaration or the class header), calls through an
        accessor returning one, and ObjectAccessor lookups. Calls of the class's own member
        functions that reach others (RemoveAllFollowers()) need the full tier."""
        code = sf.code
        for m in destructor_regex.finditer(code):
            cls = m.group(2)
            if m.group(1) and m.group(1) != cls:
                continue
            if cls not in DELETE_TYPES:
                continue
            k = skip_ws(code, m.end())
            hm = re.compile(r'(?:override|final|noexcept|\s)*').match(code, k)
            k = hm.end()
            if k >= len(code) or code[k] != '{':
                continue  # declaration, '= default' or '= delete'
            end = match_close(code, k, '{', '}')
            if end == -1:
                continue
            body = code[k:end]
            body_line0 = sf.line_of(k) - 1
            reached = {}
            for om in re.finditer(r'\bObjectAccessor\s*::\s*(\w+)', body):
                reached.setdefault(sf.line_of(k + om.start()), f'ObjectAccessor::{om.group(1)}')
            for am in re.finditer(r'(?<![\w.>:])(\w+)\s*\(\s*\)\s*->\s*(\w+)', body):
                if am.group(1) in MT002_ACCESSORS:
                    reached.setdefault(sf.line_of(k + am.start()), f'{am.group(1)}()->{am.group(2)}')
            for pm in re.finditer(r'(?<![\w.>:])([A-Za-z_]\w*)\s*(?:\[[^\]]*\]\s*)?->\s*(\w+)\s*(\(|=(?!=))', body):
                ident, member = pm.group(1), pm.group(2)
                if ident == 'this':
                    continue
                line = sf.line_of(k + pm.start())
                d = decl_type(sf, ident, line, MT002_REACH_TYPES, min_idx=body_line0)
                if d is not None:
                    t = d[0] if d[1] else None
                else:
                    t = member_type(self.root, sf, ident)
                if t in MT002_REACH_TYPES and not (cls in ITEM_OWNERS and t in ('Item', 'Bag')):
                    reached.setdefault(line, f'{ident}->{member} ({t})')
            for line, what in sorted(reached.items()):
                self.add(sf, line, 'MT002', f'~{cls} reaches another game object: {what}')

    # MT010 / MT020 -------------------------------------------------------------------------

    def check_declarations(self, sf):
        """MT010 and MT020. Declarations are found by a scope-aware statement scan (namespace,
        class and function scopes; preprocessor lines ignored). MT020 reports a non-const,
        non-synchronising static only when the file shows a runtime write: an assignment,
        ++/--, a call of a member that is not a known const accessor, its address taken, or the
        variable passed to a function (possibly by reference). Writes from other files and
        globals constructed with arguments other than plain identifiers are missed."""
        code = sf.code
        stmts = sf.statements()
        is_script = sf.relpath.startswith(SCRIPTS_PREFIX)
        test_code = sf.relpath.startswith(MT020_EXEMPT_PREFIXES)
        singletons = set()
        for st in stmts:
            if st.ctx == 'class' and 'instance' in code[st.start:st.end]:
                if re.search(r'\bstatic\b[^;]*\binstance\s*\(', code[st.start:st.end]):
                    singletons.add(st.cls_id)
        for st in stmts:
            raw = code[st.start:st.end]
            if not raw.strip():
                continue
            if st.ctx == 'class' and 'static' not in raw and protection_tag_regex.search(raw):
                continue
            if st.ctx == 'class':
                if 'static' not in raw and 'mutable' not in raw and st.cls not in MT010_CLASSES \
                        and st.cls_id not in singletons and not self.is_module_manager(st.cls):
                    continue
            elif st.ctx == 'func':
                if 'static' not in raw:
                    continue
            elif st.ctx != 'namespace':
                continue
            d = parse_decl(raw)
            if d is None and st.ctx == 'namespace':
                d = parse_direct_init(raw)
            if d is None:
                continue
            quals, type_text, name = d
            line = self.decl_line(sf, st, name)
            is_const = bool(quals & {'const', 'constexpr', 'consteval'}) or \
                re.search(r'\bconst(?:expr)?\b', type_text) is not None
            is_sync = sync_type_regex.search(type_text) is not None or 'thread_local' in quals
            where = ' (in scripts: move it into your AI class)' if is_script else ''
            by_arg = not VALUE_TYPE_REGEX.match(type_text.strip())
            if sf.relpath.startswith(MT020_EXEMPT_PREFIXES) and st.ctx != 'class':
                continue
            if st.ctx == 'func':
                if 'static' not in quals or is_const or is_sync or name in SINGLETON_NAMES:
                    continue
                func_end = match_close(code, st.func_open, '{', '}') if st.func_open is not None else -1
                if written_at_runtime(code[st.end:func_end if func_end != -1 else len(code)], name, by_arg):
                    self.add(sf, line, 'MT020', f"mutable static local '{name}'{where}")
            elif st.ctx == 'namespace':
                if 'extern' in quals or is_const or is_sync or '::' in name or name in SINGLETON_NAMES:
                    continue
                if written_at_runtime(code[st.end:], name, by_arg):
                    kind = 'static' if 'static' in quals else 'global'
                    self.add(sf, line, 'MT020', f"mutable {kind} variable '{name}'{where}")
            else:  # class scope
                if 'static' in quals:
                    if not test_code and not is_const and not is_sync and name not in SINGLETON_NAMES \
                            and self.member_written(sf, st, name, by_arg):
                        self.add(sf, line, 'MT020', f"mutable static member '{st.cls}::{name}'{where}")
                    continue
                if 'mutable' in quals and st.cls in TEMPLATE_CLASSES and not is_sync:
                    self.add(sf, line, 'MT020', f"'mutable' member '{st.cls}::{name}' of a shared template")
                    continue
                if st.cls in MT010_CLASSES or st.cls_id in singletons or self.is_module_manager(st.cls):
                    self.check_member(sf, st, line, type_text, name, singletons)

    def member_written(self, sf, st, name, by_arg=True):
        """A static data member written in its class's header or same-stem .cpp."""
        texts = [sf.code[st.end:]]
        stem, ext = os.path.splitext(sf.fullpath)
        if ext == '.h' and os.path.isfile(stem + '.cpp'):
            other = cached_source(self.root, stem + '.cpp')
            if other is not None:
                texts.append(other.code)
        return any(written_at_runtime(t, name, by_arg) for t in texts)

    def is_module_manager(self, cls):
        return bool(cls) and self.repo.is_module and re.search(r'(?:Mgr|Manager)$', cls) is not None

    def decl_line(self, sf, st, name):
        seg = sf.code[st.start:st.end]
        m = re.search(r'\b' + re.escape(name) + r'\b', seg)
        return sf.line_of(st.start + (m.start() if m else len(seg) - len(seg.lstrip())))

    def check_member(self, sf, st, line, type_text, name, singletons):
        if sync_type_regex.search(type_text):
            return
        t = type_text.strip()
        t = re.sub(r'^(?:const\s+)', '', t)
        what = None
        pm = re.match(r'^(?:\w+\s*::\s*)*(\w+)\s*(?:const\s*)?\*\s*(?:const\s*)?$', t)
        if pm and pm.group(1) in MT010_PTR_TYPES:
            what = f'raw {pm.group(1)}* member'
        elif std_container_regex.match(t):
            what = 'container member'
        else:
            am = re.match(r'^(?:\w+\s*::\s*)*(\w+)$', t)
            if am and am.group(1) in self.repo.container_aliases():
                what = f'container member ({am.group(1)})'
        if what is None:
            return
        if self.owner_checked(sf, name):
            return
        kind = 'singleton' if st.cls_id in singletons and st.cls not in MT010_CLASSES else 'class'
        self.add(sf, line, 'MT010', f"{what} '{name}' in {kind} {st.cls} is neither Synchronized nor owner-only")

    def owner_checked(self, sf, member):
        """True if a function using member (in this file or the same-stem .cpp) starts with an
        ACORE_ASSERT_OWNED check."""
        files = [sf]
        stem, ext = os.path.splitext(sf.fullpath)
        if ext == '.h' and os.path.isfile(stem + '.cpp'):
            other = cached_source(self.root, stem + '.cpp')
            if other is not None:
                files.append(other)
        for f in files:
            if 'ACORE_ASSERT_OWNED' not in f.masked:
                continue
            for m in re.finditer(r'\bACORE_ASSERT_OWNED\b', f.masked):
                end = f.masked.find('\n}', m.end())
                body = f.masked[m.end():end if end != -1 else len(f.masked)]
                if re.search(r'\b' + re.escape(member) + r'\b', body):
                    return True
        return False

    # MT050 ---------------------------------------------------------------------------------

    def check_handler_calls(self, sf):
        """Calls 'x->HandleFoo(' / 'x.HandleFoo(' of a WorldSession handler (names read from
        WorldSession.h) on a session: GetSession(), a name containing 'session', or a variable
        declared as WorldSession. WorldSession's own unqualified calls (its packet dispatch in
        WorldSession.cpp) are not reported."""
        handlers = self.repo.session_handlers()
        if not handlers:
            return
        text = sf.masked
        lanes = call_ranges(sf, 'RunInSerialLane') if 'RunInSerialLane' in text else []
        for m in handler_call_regex.finditer(text):
            name = m.group(2)
            if name not in handlers or in_ranges(lanes, m.start()):
                continue
            before = text[max(0, m.start() - 80):m.start()].rstrip()
            line = sf.line_of(m.start())
            is_session = False
            if re.search(r'\bGetSession\s*\(\s*\)$', before):
                is_session = True
            else:
                rm = re.search(r'([A-Za-z_]\w*)\s*(?:\[[^\]]*\])?$', before)
                if rm:
                    ident = rm.group(1)
                    if 'session' in ident.lower():
                        is_session = True
                    else:
                        d = decl_type(sf, ident, line, {'WorldSession'})
                        is_session = d is not None and d[0] == 'WorldSession'
            if is_session:
                self.add(sf, line, 'MT050', f'direct call of the packet handler WorldSession::{name}')

    # MT060 ---------------------------------------------------------------------------------

    def check_allowlist(self, sf):
        """Entries are the innermost brace groups (or ALLOW*/*ENTRY*( macro calls) holding string
        literals. Positional entries need a reason string, an evidence string and a commit hash
        string (or the UNCERTIFIED marker); designated ones need .reason, .evidence and .commit
        (or .certified*)."""
        groups = []
        text = sf.masked
        stack = []
        for i, c in enumerate(text):
            if c == '{':
                stack.append([i, False])
            elif c == '}' and stack:
                start, has_child = stack.pop()
                if stack:
                    stack[-1][1] = True
                if not has_child and ';' not in text[start:i]:
                    groups.append((start, i))
        for m in re.finditer(r'\b[A-Z][A-Z0-9_]*(?:ALLOW|ENTRY)[A-Z0-9_]*\s*\(', text):
            close = match_close(text, m.end() - 1, '(', ')')
            if close != -1 and not text[max(0, m.start() - 8):m.start()].rstrip().endswith('define'):
                groups.append((m.end() - 1, close))
        for start, end in groups:
            raw = sf.raw[start:end + 1]
            strings = self.literals(raw)
            if not strings:
                continue
            line = sf.line_of(start)
            missing = []
            # an entry marked UNCERTIFIED (world scope, refused) is deliberately not certified
            uncertified = re.search(r'\bUNCERTIFIED\b', text[start:end + 1]) is not None
            fields = dict(re.findall(r'\.(\w+)\s*=\s*((?:"(?:\\.|[^"\\])*"\s*)+)', raw))
            if fields:
                values = {k.lower(): ''.join(self.literals(v)).strip() for k, v in fields.items()}
                reason = values.get('reason', '')
                evidence = values.get('evidence', '')
                commit = next((v for k, v in values.items() if k.startswith(('commit', 'certified'))), '')
                if not reason:
                    missing.append('reason')
                problem = self.evidence_problem(evidence)
                if problem:
                    missing.append(problem)
                if not commit_regex.match(commit) and not uncertified:
                    missing.append('certified commit')
            else:
                rest = [s.strip() for s in strings]
                evidence = next((s for s in rest if self.looks_like_evidence(s)), '')
                if evidence:
                    rest.remove(evidence)
                commit = next((s for s in rest if commit_regex.match(s)), '')
                if commit:
                    rest.remove(commit)
                problem = self.evidence_problem(evidence)
                if problem:
                    missing.append(problem)
                if not commit and not uncertified:
                    missing.append('certified commit')
                if not any(rest):
                    missing.append('reason')
            if missing:
                self.add(sf, line, 'MT060', 'allowlist entry without ' + ', '.join(missing))

    @staticmethod
    def literals(raw):
        return [m.group(1) for m in string_literal_regex.finditer(raw)]

    @staticmethod
    def looks_like_evidence(s):
        return bool(stress_evidence_regex.match(s) or review_evidence_regex.match(s)
                    or s.startswith(('stress:', 'review:', 'test:')) or test_evidence_regex.match(s))

    def evidence_problem(self, evidence):
        if not evidence:
            return 'evidence'
        if stress_evidence_regex.match(evidence) or review_evidence_regex.match(evidence):
            return None
        tm = test_evidence_regex.match(evidence)
        if tm:
            if (tm.group(1), tm.group(2)) in self.repo.test_names():
                return None
            return f"evidence (no test {tm.group(1)}.{tm.group(2)} under src/test)"
        return "evidence (expected stress:<commit>:<summary>, a test name, or review:<reason>)"

    # MT070 ---------------------------------------------------------------------------------

    def check_bot_ai(self, sf):
        """GET_PLAYERBOT_AI(x) / GetPlayerbotAI(x) where x is not the bot itself (bot, this,
        GetBot()) and not the Player* parameter of an On* hook. A pure boolean test ("is x a
        bot?") is not reported; dereferencing, storing or passing the result is."""
        text = sf.masked
        if 'BotView' in sf.relpath:
            return
        post = call_ranges(sf, 'PostToBot') if 'PostToBot' in text else []
        for m in bot_ai_regex.finditer(text):
            if text[max(0, m.start() - 2):m.start()] == '::' or in_ranges(post, m.start()):
                continue
            close = match_close(text, m.end() - 1, '(', ')')
            if close == -1:
                continue
            arg = re.sub(r'\s+', '', text[m.end():close])
            if not arg or arg in OWN_BOT_ARGS or arg == 'nullptr' or re.search(r'\w\s*\*\s*\w', text[m.end():close]):
                continue  # own bot, or a declaration 'GetPlayerbotAI(Player* player)'
            prev = text[max(0, m.start() - 40):m.start()].rstrip()
            nxt = text[close + 1:close + 40].lstrip()
            if m.group(1) == 'GetPlayerbotAI':
                pm = re.search(r'(\w+)\s*(?:\(\s*\))?\s*(?:->|\.)$', prev)
                prev_word = prev[:pm.start()].rstrip() if pm else prev
            else:
                prev_word = prev
            if not nxt.startswith(('->', '.')) and (
                    prev_word.endswith(('!', '&&', '||')) or re.search(r'\b(?:if|while)\s*\($', prev_word)) and \
                    nxt.startswith((')', '&&', '||', '?', '==', '!=')):
                continue  # boolean test only
            line = sf.line_of(m.start())
            if self.is_hook_param(sf, line, arg):
                continue
            self.add(sf, line, 'MT070', f"reaches another bot's PlayerbotAI through {m.group(1)}({arg})")

    def is_hook_param(self, sf, line, arg):
        if not ident_regex.match(arg):
            return False
        sig = re.compile(r'\b(On\w+)\s*\(([^;{}]*)\)\s*(?:const\s*)?(?:override\s*)?(?:final\s*)?\{?\s*$')
        for idx in range(line - 1, max(-1, line - 200), -1):
            text = sf.masked_lines[idx]
            if not text.strip():
                continue
            m = sig.search(text)
            if m:
                return re.search(r'\bPlayer\s*\*\s*' + re.escape(arg) + r'\b', m.group(2)) is not None
            if re.match(r'^\S', text) and not text.startswith(('{', '#')):
                return False  # reached a 0-column line: left the function
        return False

    # MT080 ---------------------------------------------------------------------------------

    def check_scripts_api(self, sf):
        for m in threading_api_regex.finditer(sf.code):
            what = m.group(1) or (m.group(2) + '::')
            self.add(sf, sf.line_of(m.start()), 'MT080', f'map-threading API {what} used in a script')
        for m in threading_include_regex.finditer(sf.raw):
            self.add(sf, sf.line_of(m.start()), 'MT080', f'script includes {m.group(1)}')

    # MT090 ---------------------------------------------------------------------------------

    def check_group_walks(self, sf):
        """GetFirstMember() / GetMemberSlots() called on another object (a group pointer)
        without GetLock() or LockedMembers() earlier in the same function. Group's own
        member functions walking m_memberSlots are not covered."""
        text = sf.masked
        for m in group_walk_regex.finditer(text):
            line = sf.line_of(m.start())
            start = sf.function_start_line(line)
            # an inline function in a class body has no 0-column '{': use the nearest 'Get(...)' lines
            window = '\n'.join(sf.masked_lines[start:line])
            if group_lock_regex.search(window):
                continue
            self.add(sf, line, 'MT090', f'walks group members ({m.group(1)}) without the group lock')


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


# ---------------------------------------------------------------------------------------------
# Full tier (libclang)
# ---------------------------------------------------------------------------------------------

# Pinned libclang: the PyPI wheel 'libclang' bundles the shared library and the clang.cindex
# bindings of the same release. Install with: pip install libclang==18.1.1
LIBCLANG_VERSION = '18.1.1'
# GCC-only driver flags that clang rejects; dropped from compile_commands.json arguments.
GCC_ONLY_FLAGS = re.compile(r'^-(?:fno-var-tracking-assignments|fconcepts-diagnostics-depth=.*|fno-gnu-unique|'
                            r'fno-ipa-.*|fipa-.*|flto-partition=.*|fno-semantic-interposition|fuse-linker-plugin|'
                            r'fmax-errors=.*|fdiagnostics-color.*)$')


def load_libclang():
    """Return (cindex module, Index) or (None, message)."""
    try:
        import clang.cindex as cindex  # noqa: imported lazily: only the full tier needs it
    except ImportError:
        return None, f'the libclang Python package is not installed (pip install libclang=={LIBCLANG_VERSION})'
    try:
        from importlib import metadata
        installed = metadata.version('libclang')
        if installed != LIBCLANG_VERSION:
            print(f'mt-check: warning: libclang {installed} installed, {LIBCLANG_VERSION} is pinned',
                  file=sys.stderr)
    except Exception:  # bindings from a system package: no wheel metadata
        pass
    try:
        index = cindex.Index.create()
    except Exception as exc:  # LibclangError when the shared library cannot be loaded
        return None, f'the libclang shared library could not be loaded: {exc}'
    return cindex, index


class FullChecker:
    """libclang tier. Parses every translation unit of compile_commands.json under src/ (or,
    in diff mode, the changed .cpp files and the same-stem .cpp of changed headers) and walks
    the code of this repository.

    Rules implemented: MT001 (delete of an expression whose static type is a pointer to a
    4.1 type or a subclass, 'delete this' included), MT030 (lambda captures of pointers to
    game-object types, explicit, init or implicit through [=]; 'this' into another object's
    queue; by-reference captures), MT031 (calls of ObjectAccessor members inside a deferred
    lambda). MT100 needs constness of the called member and a colour-pass reachability graph
    (from the Map::Update colour pass entry points); it is not implemented yet.

    Written without access to a compile database on the development machine: the cursor
    handling follows the libclang 18 Python bindings and is meant to be tuned on the Linux box.
    """

    def __init__(self, root, cindex, index, build_dir, repo):
        self.root = root
        self.ci = cindex
        self.index = index
        self.build_dir = build_dir
        self.repo = repo
        self.hits = []
        self.warnings = []
        self._seen = set()
        self._type_cache = {}
        self._sources = {}
        K = cindex.CursorKind
        self.K = K

    # helpers -----------------------------------------------------------------------------

    def relpath_of(self, cursor):
        loc = cursor.location
        if loc.file is None:
            return None
        full = os.path.normpath(os.path.abspath(loc.file.name))
        try:
            rel = os.path.relpath(full, self.root).replace('\\', '/')
        except ValueError:
            return None
        if rel.startswith('..') or not rel.startswith('src/'):
            return None
        return rel

    def source(self, relpath):
        if relpath not in self._sources:
            try:
                self._sources[relpath] = SourceFile(self.root, relpath)
            except OSError:
                self._sources[relpath] = None
        return self._sources[relpath]

    def add(self, cursor, rule, message):
        rel = self.relpath_of(cursor)
        if rel is None or rel.startswith(EXEMPT_PREFIXES):
            return
        line = cursor.location.line
        key = (rel, line, rule, message)
        if key in self._seen:
            return
        self._seen.add(key)
        sf = self.source(rel)
        text = ' '.join(sf.raw_lines[line - 1].split()) if sf and line - 1 < len(sf.raw_lines) else ''
        self.hits.append((rel, line, rule, message, text))

    def class_matches(self, decl, names):
        """Name of the class in names that decl is or derives from, else None."""
        if decl is None or decl.kind not in (self.K.CLASS_DECL, self.K.STRUCT_DECL, self.K.CLASS_TEMPLATE):
            return None
        defn = decl.get_definition() or decl
        usr = defn.get_usr()
        key = (usr, tuple(sorted(names)))
        if key in self._type_cache:
            return self._type_cache[key]
        self._type_cache[key] = None  # recursion guard
        result = defn.spelling if defn.spelling in names else None
        if result is None:
            for child in defn.get_children():
                if child.kind == self.K.CXX_BASE_SPECIFIER:
                    base = child.type.get_canonical().get_declaration()
                    result = self.class_matches(base, names)
                    if result:
                        break
        self._type_cache[key] = result
        return result

    def pointee_class(self, typ, names):
        t = typ.get_canonical()
        if t.kind != self.ci.TypeKind.POINTER:
            return None
        return self.class_matches(t.get_pointee().get_canonical().get_declaration(), names)

    # translation units -------------------------------------------------------------------

    def compile_args(self, cmd):
        args = list(cmd.arguments)[1:]
        out = []
        skip = False
        src = os.path.normpath(os.path.join(cmd.directory, cmd.filename))
        for a in args:
            if skip:
                skip = False
                continue
            if a in ('-c', '-MD', '-MMD'):
                continue
            if a in ('-o', '-MF', '-MT', '-MQ'):
                skip = True
                continue
            if GCC_ONLY_FLAGS.match(a):
                continue
            if os.path.normpath(os.path.join(cmd.directory, a)) == src:
                continue
            if a.startswith('-I') and len(a) > 2 and not os.path.isabs(a[2:]):
                a = '-I' + os.path.normpath(os.path.join(cmd.directory, a[2:]))
            out.append(a)
        out += ['-Wno-unknown-warning-option', '-Qunused-arguments', '-ferror-limit=0']
        clang = shutil.which('clang')
        if clang:
            try:
                rd = subprocess.run([clang, '-print-resource-dir'], capture_output=True, text=True).stdout.strip()
                if rd:
                    out += ['-resource-dir', rd]
            except OSError:
                pass
        return out, src

    def run(self, wanted):
        """wanted: set of relpaths to parse (None = every TU under src/)."""
        try:
            db = self.ci.CompilationDatabase.fromDirectory(self.build_dir)
        except Exception as exc:
            print(f'mt-check: no compile_commands.json in {self.build_dir}: {exc}', file=sys.stderr)
            return 2
        targets = []
        for cmd in db.getAllCompileCommands():
            src = os.path.normpath(os.path.join(cmd.directory, cmd.filename))
            try:
                rel = os.path.relpath(src, self.root).replace('\\', '/')
            except ValueError:
                continue
            if rel.startswith('..') or not rel.startswith('src/') or rel.startswith(EXEMPT_PREFIXES):
                continue
            if wanted is not None and rel not in wanted:
                continue
            targets.append((rel, cmd))
        for n, (rel, cmd) in enumerate(targets, 1):
            args, src = self.compile_args(cmd)
            try:
                tu = self.index.parse(src, args=args,
                                      options=self.ci.TranslationUnit.PARSE_DETAILED_PROCESSING_RECORD)
            except Exception as exc:
                self.warnings.append((rel, 1, f'libclang could not parse this file: {exc}'))
                continue
            errors = [d for d in tu.diagnostics if d.severity >= self.ci.Diagnostic.Error]
            if errors:
                self.warnings.append((rel, 1, f'{len(errors)} parse error(s), first: {errors[0].spelling}'))
            for child in tu.cursor.get_children():
                if self.relpath_of(child) is not None:
                    self.walk(child, None, ())
            if n % 100 == 0:
                print(f'mt-check: {n}/{len(targets)} translation units', file=sys.stderr)
        return 0

    # walk ---------------------------------------------------------------------------------

    FUNCTION_KINDS = ('CXX_METHOD', 'FUNCTION_DECL', 'CONSTRUCTOR', 'DESTRUCTOR', 'FUNCTION_TEMPLATE',
                      'CONVERSION_FUNCTION')

    def walk(self, cursor, func, lambdas):
        """func: enclosing function cursor; lambdas: ((lambda cursor, call name), ...) enclosing."""
        K = self.K
        kind = cursor.kind
        if kind.name in self.FUNCTION_KINDS:
            func = cursor
        if kind == K.CXX_DELETE_EXPR:
            self.check_delete(cursor, func, lambdas)
        elif kind == K.CALL_EXPR:
            name = cursor.spelling
            if name in ASYNC_CALLS:
                for lam in self.lambda_args(cursor):
                    self.check_lambda_captures(cursor, lam, func)
                    for child in lam.get_children():
                        self.walk(child, func, lambdas + ((lam, name),))
                    # the lambda subtree was walked with its context; walk the rest normally
                lam_ids = {lam.hash for lam in self.lambda_args(cursor)}
                for child in cursor.get_children():
                    if child.hash not in lam_ids and not self.contains_lambda(child, lam_ids):
                        self.walk(child, func, lambdas)
                return
            if lambdas and lambdas[-1][1] in DEFERRED_CALLS:
                ref = cursor.referenced
                parent = ref.semantic_parent if ref is not None else None
                if parent is not None and parent.spelling == 'ObjectAccessor':
                    self.add(cursor, 'MT031',
                             f'ObjectAccessor lookup inside a deferred lambda ({lambdas[-1][1]})')
        for child in cursor.get_children():
            self.walk(child, func, lambdas)

    def lambda_args(self, call):
        out = []
        for arg in call.get_arguments():
            lam = self.find_lambda(arg, 4)
            if lam is not None:
                out.append(lam)
        return out

    def find_lambda(self, cursor, depth):
        if cursor.kind == self.K.LAMBDA_EXPR:
            return cursor
        if depth == 0:
            return None
        for child in cursor.get_children():
            found = self.find_lambda(child, depth - 1)
            if found is not None:
                return found
        return None

    def contains_lambda(self, cursor, ids):
        if cursor.hash in ids:
            return True
        return any(self.contains_lambda(c, ids) for c in cursor.get_children())

    # MT001 --------------------------------------------------------------------------------

    def check_delete(self, cursor, func, lambdas):
        rel = self.relpath_of(cursor)
        if rel is None or rel.startswith(MT001_EXEMPT_PREFIXES):
            return
        if func is not None and func.spelling in ('DeferDelete',):
            return
        if any(call in PASS_END_CALLS for _, call in lambdas):
            return  # already deferred to the end of the pass
        operands = list(cursor.get_children())
        if not operands:
            return
        operand = operands[0]
        # members freed by their owner's destructor are private sub-objects
        if func is not None and func.kind == self.K.DESTRUCTOR and self.is_member_ref(operand):
            return
        cls = self.pointee_class(operand.type, DELETE_TYPES)
        if cls:
            what = 'this' if self.strip(operand).kind == self.K.CXX_THIS_EXPR else 'an expression'
            self.add(cursor, 'MT001', f"'delete' of {what} of type {cls}* (or a subclass)")

    def strip(self, cursor):
        while cursor.kind in (self.K.UNEXPOSED_EXPR, self.K.PAREN_EXPR, self.K.CSTYLE_CAST_EXPR,
                              self.K.CXX_STATIC_CAST_EXPR):
            children = list(cursor.get_children())
            if not children:
                break
            cursor = children[-1]
        return cursor

    def is_member_ref(self, cursor):
        c = self.strip(cursor)
        if c.kind == self.K.MEMBER_REF_EXPR:
            children = list(c.get_children())
            return not children or self.strip(children[0]).kind == self.K.CXX_THIS_EXPR
        return False

    # MT030 --------------------------------------------------------------------------------

    def capture_list(self, lam):
        tokens = [t.spelling for t in lam.get_tokens()]
        if not tokens or tokens[0] != '[':
            return []
        depth, cur, parts = 0, [], []
        for tok in tokens:
            if tok in ('[', '(', '{', '<'):
                depth += 1
                if depth == 1:
                    continue
            elif tok in (']', ')', '}', '>'):
                depth -= 1
                if depth == 0:
                    break
            if tok == ',' and depth == 1:
                parts.append(' '.join(cur))
                cur = []
            else:
                cur.append(tok)
        if cur:
            parts.append(' '.join(cur))
        return [p.strip() for p in parts if p.strip()]

    def receiver_is_own(self, call, func):
        """True when the queue the lambda goes into belongs to the enclosing object: the call has
        no explicit object, or its object is 'this' or a field of 'this'."""
        children = list(call.get_children())
        if not children:
            return True
        callee = self.strip(children[0])
        if callee.kind != self.K.MEMBER_REF_EXPR:
            return True  # free function or implicit this
        objs = list(callee.get_children())
        if not objs:
            return True
        obj = self.strip(objs[0])
        if obj.kind == self.K.CXX_THIS_EXPR:
            return True
        if obj.kind == self.K.MEMBER_REF_EXPR:
            inner = list(obj.get_children())
            return not inner or self.strip(inner[0]).kind == self.K.CXX_THIS_EXPR
        if func is not None and func.semantic_parent is not None:
            own = func.semantic_parent.spelling
            if own in MAP_CLASSES:
                return True
        return False

    def check_lambda_captures(self, call, lam, func):
        caps = self.capture_list(lam)
        bad = []
        for cap in caps:
            c = cap.replace(' ', '')
            if c in ('this', '*this'):
                if c == '*this' or not self.receiver_is_own(call, func):
                    bad.append(f"'{c}'")
            elif c == '&':
                bad.append("'&' (default by-reference)")
            elif c.startswith('&'):
                bad.append(f"'{c}' (by reference)")
        lam_extent = (lam.extent.start.offset, lam.extent.end.offset)
        lam_file = lam.location.file.name if lam.location.file else None
        for child in lam.get_children():
            # explicit captures are visited as VARIABLE_REF children; init captures as VAR_DECL
            if child.kind in (self.K.VARIABLE_REF, self.K.VAR_DECL):
                var = child.referenced if child.kind == self.K.VARIABLE_REF else child
                if var is not None:
                    cls = self.pointee_class(var.type, CAPTURE_PTR_TYPES)
                    if cls:
                        bad.append(f"'{child.spelling}' ({cls}*)")
        if '=' in [c.replace(' ', '') for c in caps]:
            for ref in lam.walk_preorder():
                if ref.kind != self.K.DECL_REF_EXPR:
                    continue
                var = ref.referenced
                if var is None or var.kind not in (self.K.VAR_DECL, self.K.PARM_DECL):
                    continue
                vfile = var.location.file.name if var.location.file else None
                if vfile == lam_file and lam_extent[0] <= var.extent.start.offset <= lam_extent[1]:
                    continue  # declared inside the lambda
                if var.semantic_parent is None or var.semantic_parent.kind.name not in self.FUNCTION_KINDS:
                    continue  # globals and members are not captured
                cls = self.pointee_class(var.type, CAPTURE_PTR_TYPES)
                if cls:
                    bad.append(f"'{var.spelling}' ({cls}*, implicit by copy)")
        if bad:
            seen = []
            for b in bad:
                if b not in seen:
                    seen.append(b)
            self.add(lam, 'MT030', f'{call.spelling} lambda captures {", ".join(seen)}')


# ---------------------------------------------------------------------------------------------
# Suppressions, baselines, reporting
# ---------------------------------------------------------------------------------------------

def apply_suppressions(root, hits, warnings):
    kept = []
    files_cache = {}
    for hit in hits:
        relpath, line, rule = hit[0], hit[1], hit[2]
        lines = files_cache.get(relpath)
        if lines is None:
            try:
                with open(os.path.join(root, relpath), 'r', encoding='utf-8', errors='replace') as f:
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
                        warnings.append(
                            (relpath, idx + 1, f'mt-check suppression for {rule} has no reason'))
                    break
        if not suppressed:
            kept.append(hit)
    return kept


def baseline_key(hit):
    return f'{hit[2]}\t{hit[0]}\t{hit[4]}'


def load_baseline(path, entries=None):
    """Baseline entries with their occurrence counts (an entry may be listed several times)."""
    if entries is None:
        entries = defaultdict(int)
    if os.path.isfile(path):
        with open(path, 'r', encoding='utf-8') as f:
            for line in f:
                line = line.rstrip('\r\n')
                if line and not line.startswith('#'):
                    entries[line] += 1
    return entries


def write_baseline(path, hits, header):
    keys = sorted(baseline_key(h) for h in hits)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w', encoding='utf-8', newline='\n') as f:
        for line in header:
            f.write('# ' + line + '\n')
        for k in keys:
            f.write(k + '\n')
    return len(keys)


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
            on_changed = [h for h in group if on_changed_line(changed, h[0], h[1])]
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


def rule_counts(hits):
    counts = defaultdict(int)
    for h in hits:
        counts[h[2]] += 1
    return ', '.join(f'{r}: {counts[r]}' for r in sorted(counts)) or 'no hits'


def main():
    parser = argparse.ArgumentParser(description='Map threading checker.')
    tier = parser.add_mutually_exclusive_group()
    tier.add_argument('--quick', action='store_true', help='run the regex tier (the default)')
    tier.add_argument('--full', action='store_true',
                      help=f'run the libclang tier (needs libclang=={LIBCLANG_VERSION} and -p)')
    parser.add_argument('-p', '--build-dir', help='build directory holding compile_commands.json (--full)')
    parser.add_argument('--base', default=DEFAULT_BASE, help=f'git ref to diff against (default {DEFAULT_BASE})')
    parser.add_argument('--all', action='store_true', help='scan every file under src/')
    parser.add_argument('--root', default=os.getcwd(), help='repository root (default: current directory)')
    parser.add_argument('--update-baseline', action='store_true',
                        help='rewrite the baseline(s) from a full scan')
    parser.add_argument('--baseline-changed-lines', action='store_true',
                        help='with --update-baseline: also baseline hits on lines changed since --base')
    certs = parser.add_argument_group('certificates (MT061)')
    certs.add_argument('--certs', action='store_true',
                       help='check every allowlist certificate against apps/codestyle/mt-certs.lock, and that git '
                            'keeps their commits')
    certs.add_argument('--bootstrap', action='store_true',
                       help='with --certs: write the lock from the commit each row was certified at (stale '
                            'rows show up)')
    certs.add_argument('--force', action='store_true', help='with --bootstrap: overwrite an existing lock')
    certs.add_argument('--show', metavar='KEY', help='with --certs: the anchor diff since the row was read')
    certs.add_argument('--recertify', metavar='KEY', nargs='+',
                       help='with --certs: record the current anchors of KEY... (or "all") as read at HEAD')
    certs.add_argument('--since', metavar='REF',
                       help='with --certs: the certificates whose anchors changed since REF (before finishing an '
                            'upstream merge)')
    parser.add_argument('--counts', action='store_true',
                        help='print hit counts per rule before suppressions and baselines are applied')
    args = parser.parse_args()

    root = os.path.abspath(args.root)
    if not os.path.isdir(os.path.join(root, 'src')):
        print(f'mt-check: no src/ directory under {root}', file=sys.stderr)
        return 2

    if args.certs:
        return mt_certs.certs_main(root, args)

    full = None
    if args.full:
        if not args.build_dir:
            print('mt-check: --full needs -p <build dir> (the directory holding compile_commands.json)',
                  file=sys.stderr)
            return 2
        cindex, index = load_libclang()
        if cindex is None:
            print(f'mt-check: --full is unavailable: {index}', file=sys.stderr)
            return 2
        full = (cindex, index)

    scan_all = args.all or args.update_baseline
    changed = None
    have_base = ref_exists(root, args.base)
    if not scan_all:
        if have_base:
            changed = changed_lines(root, args.base)
        if changed is None:
            print(f"mt-check: ref '{args.base}' not found, scanning all files", file=sys.stderr)
            scan_all = True

    if scan_all:
        files = all_source_files(root)
    else:
        files = sorted(p for p in changed if os.path.isfile(os.path.join(root, p)))

    if full is not None:
        checker = FullChecker(root, full[0], full[1], os.path.abspath(args.build_dir), RepoInfo(root))
        wanted = None
        if not scan_all:
            wanted = {p for p in files if p.endswith('.cpp')}
            wanted |= {p[:-2] + '.cpp' for p in files if p.endswith('.h')}
        status = checker.run(wanted)
        if status:
            return status
        hits, warnings = checker.hits, checker.warnings
        baseline_paths = {FULL_BASELINE_REL: None}
    else:
        checker = Checker(root)
        for relpath in files:
            checker.check_file(relpath)
        hits, warnings = checker.hits, checker.warnings
        baseline_paths = {STATICS_BASELINE_REL: STATICS_RULES, BASELINE_REL: None}

    if args.counts:
        print(f'mt-check: hits before suppressions and baselines: {rule_counts(hits)}')

    # Whole changed files are scanned so baseline occurrence counts stay comparable;
    # only hits on changed lines are reported (see filter_baseline).
    hits = apply_suppressions(root, hits, warnings)
    if changed is not None:
        warnings = [w for w in warnings if on_changed_line(changed, w[0], w[1])]
    hits.sort(key=lambda h: (h[0], h[1], h[2]))

    def rules_of(rel, h):
        rules = baseline_paths[rel]
        if rules is not None:
            return h[2] in rules
        claimed = set(r for v in baseline_paths.values() if v for r in v)
        return h[2] not in claimed

    if args.update_baseline:
        skipped = []
        if have_base and not args.baseline_changed_lines:
            base_changed = changed_lines(root, args.base) or {}
            skipped = [h for h in hits if h[0] in base_changed and on_changed_line(base_changed, h[0], h[1])]
            hits = [h for h in hits if not (h[0] in base_changed and on_changed_line(base_changed, h[0], h[1]))]
        tier_name = '--full -p <build dir>' if full is not None else '--quick'
        for rel in baseline_paths:
            subset = [h for h in hits if rules_of(rel, h)]
            what = 'mutable statics (MT020)' if baseline_paths[rel] else 'existing hits'
            header = [f'mt-check baseline: {what} that are not reported.',
                      'Format: RULE<TAB>path<TAB>normalized line text. Regenerate with',
                      f'  python apps/codestyle/mt-check.py {tier_name} --all --update-baseline']
            n = write_baseline(os.path.join(root, rel), subset, header)
            print(f'mt-check: baseline written to {os.path.join(root, rel)} ({n} entries; {rule_counts(subset)})')
        for relpath, line, rule, message, _ in skipped:
            print(f'{display_path(root, relpath)}:{line}: not baselined (changed since {args.base}): '
                  f'{rule} {message}')
        return 0

    baseline = defaultdict(int)
    for rel in baseline_paths:
        load_baseline(os.path.join(root, rel), baseline)
    reported = filter_baseline(hits, baseline, changed)
    if changed is not None:
        # hits off the changed lines are pre-existing even when no baseline lists them
        reported = [h for h in reported if on_changed_line(changed, h[0], h[1])]

    if full is None:
        # certificates are checked in full on every run: an anchor can change in a file the diff does not touch
        reported += [(rel, line, 'MT061', msg, '') for rel, line, msg in mt_certs.lint(root)]

    for relpath, line, msg in warnings:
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
