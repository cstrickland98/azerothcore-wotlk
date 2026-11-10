# Map threading

Continents can update on several threads (`MapUpdate.ThreadsPerMap` > 1, a fork feature): grids run in four
colour passes of a 2x2 checkerboard, and each grid task may change only objects in its owned area (its grid plus
half a grid around it). Full reference: `doc/MapThreading.md` (invariants, state-access matrix, error IDs).
Code: `src/server/game/Maps/MapThreading.*`, `Map.h` (threading block), `MapMgr::AtTickEnd`,
`MapThreadingAllowlist.*`. Until the rename lands the code uses v1 names (`IsParallelPhase`, `CanWriteNow`,
`MT_ASSERT_WRITABLE`, `DeferToPhaseEnd`); the doc's appendix maps them.

## Rules

- `MapUpdate.ThreadsPerMap = 1` must behave and perform as upstream. Every new path is compile-time cheap or gated
  on a per-map constant or `InColourPass()`; never on a global flag.
- Answer the three questions for every core change: in a colour pass? object in reach (`CanChange`)? deleting,
  adding a container, or adding a static?
- Change an object you may not own through `map->RunOnOwner(obj, fn)`; two objects with different owners through
  `map->AtPassEnd(fn)`; another map or a world-thread-only manager through `sMapMgr->AtTickEnd(fn)`.
- Queued lambdas capture values and `ObjectGuid`s, never object pointers or `&` (MT030). Resolve GUIDs inside them
  with `map->FindObjectForDeferredOp(guid)` and check `IsInWorld()`, not `ObjectAccessor` (MT031).
- Free game objects, auras, spells, groups, items and sessions with `DeferDelete`, never `delete` (MT001). Work on
  other objects at free time goes in the type's `Unlink()`, never the destructor (MT002).
- Other objects beyond the owned area: published fields only; containers only when `CanReadContainers(obj)`.
- New containers on shared objects: owner-only with `ACORE_ASSERT_OWNED(this)` in each mutator, or
  `Acore::Synchronized<T>` (MT010). New statics: `Synchronized`, world-thread-only, or moved into an object (MT020).
- Group members: `Group::LockedMembers()`; no game code under `GetLock()` or any leaf/link lock (MT090).
- No threading API under `src/server/scripts/` (MT080). Scripts run serially.
- A new error ID is a `RULE_*` constant in `MapThreading.h` plus a `### MT-Rnn` section in `doc/MapThreading.md`.

## Verify

- `python apps/codestyle/codestyle-cpp.py` (runs `mt-check.py --quick` and `mt-error-ids.py`).
- `python apps/codestyle/mt-check.py --quick --base intramap-v2-start`; for the module add
  `--root <module checkout>`.
- Suppress a checker hit only with `// mt-check: allow MT0xx <reason>`.
