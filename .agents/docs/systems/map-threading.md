# Map threading

Continents can update on several threads (`MapUpdate.ThreadsPerMap` > 1, a fork feature): grids run in four
colour passes of a 2x2 checkerboard, and each grid task may change only objects in its owned area (its grid plus
half a grid around it). Full reference: `doc/MapThreading.md` (invariants, state-access matrix, allowlist, error IDs).
Code: `src/server/game/Maps/MapThreading.*` (checks, reports, `DeferDelete`), `MapThreadingPass.*` (grid tasks,
passes, `FinishPass`, worker scratch), `MapThreadingAllowlist.*`, `Map.h` (threading block), `MapMgr::AtTickEnd`.
The v1 names are retired; the doc's appendix maps them.

## Rules

- `MapUpdate.ThreadsPerMap = 1` must behave and perform as upstream. Every new path is compile-time cheap or gated
  on a per-map constant or `InColourPass()`; never on a global flag.
- Answer the three questions for every core change: in a colour pass? object in reach (`CanChange`)? deleting,
  adding a container, or adding a static?
- Change an object you may not own through `map->RunOnOwner(obj, fn)` (another map's object goes to the tick end by
  itself); an interaction that must leave the pass even when owned through `RunOnOwnerAtPassEnd`; two objects with
  different owners through `map->AtPassEnd(fn)`; a world-thread-only manager through `sMapMgr->AtTickEnd(fn)`.
- Queued lambdas capture values and `ObjectGuid`s, never object pointers or `&` (MT030). Resolve GUIDs inside them
  with `map->FindObjectForDeferredOp(guid)` and check `IsInWorld()`, not `ObjectAccessor` (MT031).
- A queued `RunOnOwner` / `RunOnOwnerAtPassEnd` body is skipped when its target left the world before it runs. Work
  that must still happen then (unlink a pointer or slot, end combat, remove an aura, undo state set earlier) passes
  `Acore::MapThreading::EvenOutOfWorld` before the body.
- Queued bodies must not throw: a throw in a grid task, a pass-end body or a tick-end body aborts the server.
- Free game objects, auras, spells, groups, items and sessions with `DeferDelete`, never `delete` (MT001). Work on
  other objects at free time goes in the type's `Unlink()`, never the destructor (MT002).
- Other objects beyond the owned area: published fields only (`GetPublished*`, `HasUnitState`, the distance helpers
  including `GetExactDist*` / `IsInDist*`, `IsPublishedSpawned`; not plain `GetPositionX/Y/Z`); containers and
  sub-objects only when `CanReadContainers(obj)`.
- New containers on shared objects: owner-only with `ACORE_ASSERT_OWNED(this)` in each mutator, or
  `Acore::Synchronized<T>`, declared with its `ProtectionTags.h` tag (`ACORE_OWNER_ONLY`, `ACORE_LINK_LOCKED`,
  `ACORE_WORLD_THREAD_ONLY`, `ACORE_SERIAL_ONLY`) (MT010). New statics: `Synchronized`, world-thread-only, or moved into an object (MT020).
- Group members: `Group::LockedMembers()`; no game code under `GetLock()` or any leaf/link lock (MT090).
- No threading API under `src/server/scripts/` (MT080). Scripts run serially unless the allowlist certifies them
  (`MapThreadingAllowlist.cpp`: SmartAI action/event/target tables, named creature/gameobject/aura scripts, ScriptMgr
  scripts per hook). A certified script changes other objects only through core calls that already reach their owner.
  A new row needs scope, reason, evidence and the commit it was read at (MT060), and its fingerprint in
  `apps/codestyle/mt-certs.lock` (`mt-check.py --certs --recertify KEY`). MT061 flags a row whose anchor code
  (SmartAI case block, script class, hook callers, `mt-certs.anchors`) changed since: read it with
  `--certs --show KEY`, then recertify, fix the code, or mark the row `UNCERTIFIED`. Never recertify unread.
- Spell scripts have no allowlist: they run in the task of the spell's caster, so a hit or tick on another task's
  object leaves the pass before its hooks run (checks builds report MT-R09). An aura script with interaction hooks
  makes its owner's interactions leave the pass unless it has an `Aura` named-script row.
- A new error ID is a `RULE_*` constant in `MapThreading.h` plus a `### MT-Rnn` section in `doc/MapThreading.md`.

## Verify

- `python apps/codestyle/codestyle-cpp.py` (runs `mt-check.py --quick` and `mt-error-ids.py`).
- `python apps/codestyle/mt-check.py --quick --base intramap-v2-start`; for the module add
  `--root <module checkout>`.
- Certificates: `python apps/codestyle/mt-check.py --certs` (add `--root <module checkout>` for the module). After an
  upstream merge: `--certs --since <pre-merge commit>`, and read each row it lists.
- Suppress a checker hit only with `// mt-check: allow MT0xx <reason>`.
- Runtime hits: `.debug threading violations`, and the `maps.threading` log (stacks: see the doc's Server owners).
- Thread count per continent: `.debug threading status` (configured, effective, reason, first culprits), the startup
  summary after `World Initialized`, and the 30-minute `Still on one thread:` ERROR for a reach or script fallback
  (both MapUpdate.ThreadsPerMap > 1).
  The record is filled in `SetThreadsPerMapFor` (MapMgr.cpp); a new fallback cause needs its own reason there.
