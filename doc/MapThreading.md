# Map threading

How a continent is updated by several threads at once (`MapUpdate.ThreadsPerMap` > 1), what code may do while
that runs, and what the checks mean. This is a fork feature; upstream AzerothCore updates each map on one thread.

Names: the code uses the names in this document. The v1 names are gone from the code; the
[appendix](#appendix-v1-and-v2-names) maps them.

Where code and this document disagree, the code wins and this document gets fixed.

Code: `src/server/game/Maps/MapThreading.*` (ownership tests, checks, violation reports, `DeferDelete`),
`MapThreadingPass.*` (the map's colour-pass update: `BuildGridTasks`, `UpdateParallel`, `FinishPass`, the per-worker
scratch, the per-minute reports), `MapThreadingAllowlist.*` (certified SmartAI types and scripts, the hook tables),
the threading block of `Map.h` (`RunOnOwner` and friends), `MapMgr::AtTickEnd`.

## Contents

- [Invariants](#invariants)
- [Lane order](#lane-order)
- [The three questions](#the-three-questions)
- [State-access matrix](#state-access-matrix)
- [How a tick runs](#how-a-tick-runs)
- [Who needs to know what](#who-needs-to-know-what)
- [I want to ... use ...](#i-want-to--use-)
- [The allowlist](#the-allowlist)
- [Server owners](#server-owners)
- [Checked surface](#checked-surface)
- [Error IDs](#error-ids)
- [Appendix: v1 and v2 names](#appendix-v1-and-v2-names)

## Invariants

Every rule, check and error ID below cites one of these.

| ID | Invariant |
|---|---|
| I1 | With `MapUpdate.ThreadsPerMap = 1` (the default) the server behaves as upstream, and the threading code costs nothing measurable. |
| I2 | At any moment an object has at most one writer. In a colour pass that is the grid task whose owned area holds the object; serial-only objects are written only in serial steps. |
| I3 | An interaction between two objects (hit, swing, tick, proc, aura, threat, spawn) runs where both sides may be changed, or the whole interaction is replayed at the end of the pass or in the serial epilogue. Nothing about the target is computed in the colour pass. |
| I4 | Every object updates exactly once per tick, as at N = 1. |
| I5 | Reads are free inside the owned area. Beyond it, only published fields are read; containers, strings and sub-object pointers (current spell, movement generator, vehicle kit) are never read across tasks. `CanReadContainers(obj)` is the test. |
| I6 | No object another thread can reach is freed before every such thread has moved on. Freeing goes through `DeferDelete`, which frees inline when no map updates and otherwise at the end of the tick, on the world thread, when no map updates (`MapMgr::RunWorldDrain` takes every map's retire list); destructors touch only their own memory and private sub-objects. |
| I7 | Queued work runs in the tick that queued it (pass end, then tick end), and objects removed during a tick are freed only after it (DeferDelete, world drain). So queued work captures values and GUIDs and resolves them when it runs; a pointer it must keep (the object it unlinks, a player) is a `TickBound<T>`, checked against the world drain in checks builds, or is held by a count the object honours before it is freed (an aura's pending remote unapplies, a held periodic tick). |
| I8 | Other maps, and world-thread-only managers, are changed only on the world thread (`AtTickEnd`). |
| I9 | Shared mutable state (containers on shared objects, statics, singletons) is owner-only, `Acore::Synchronized<T>`, or written only on the world thread outside map updates. |
| I10 | Locks nest by tier (group, then link, then leaf). No game code runs under a link or leaf lock; the group lock is held only to copy member GUIDs. |
| I11 | Scripts under `src/server/scripts/` use no threading API. They run in a serial step, as on one thread, unless the allowlist certifies them (a certified script writes only its own creature). |
| I12 | Queued work runs in grid order, never in the order workers happened to finish. |

## Lane order

Code runs in one of four places. Work moves only to the right (later, and on fewer threads):

```
colour pass  <  end of pass  <  serial step  <  world thread
(grid task,     (one thread,    (prologue or     (end of tick, after
 N at once)      this map)       epilogue, one    every map; also
                                 thread, this     outside map updates)
                                 map)
```

- A colour pass may queue work for the end of its pass (`RunOnOwner`, `RunOnOwnerAtPassEnd`, `AtPassEnd`), for the
  serial epilogue (replays), or for the world thread (`AtTickEnd`; `RunOnOwner` on an object of another map goes
  there by itself).
- An end-of-pass or serial-step body may queue for the world thread.
- Nothing queues back into a colour pass.

## The three questions

A change to core code needs three answers:

1. **Am I in a colour pass?** `map->InColourPass()`. If the code can never run in one (a command handler, a
   world-thread manager, a script), nothing below applies.
2. **Is the object in reach?** `map->CanChange(obj)`. If not, use `RunOnOwner`, `AtPassEnd` or `AtTickEnd`
   ([I want to ...](#i-want-to--use-)). In most code, call `RunOnOwner` and let it decide.
3. **Am I deleting something, adding a container, or adding a static?** Delete with `DeferDelete`. A new container
   on a shared object is owner-only (`ACORE_ASSERT_OWNED(this)` in its mutators) or `Acore::Synchronized<T>`. A new
   static is `Synchronized`, world-thread-only, or moved into an object.

## State-access matrix

"Owned" means the running code may change the object: `CanChange(obj)` is true. Outside a colour pass every object
of the running map is owned.

| Context | Owned objects: fields | Owned objects: containers | Other objects: published fields | Other objects: containers | Map containers and globals |
|---|---|---|---|---|---|
| Colour pass (grid task) | read and write | read and write; mutators carry `ACORE_ASSERT_OWNED` | read with `GetPublished*()` | read only if `CanReadContainers(obj)`; write with `RunOnOwner(obj, fn)` | this map: through its locked or staged accessors; other maps: `AtTickEnd`; globals: `Synchronized`, else `AtTickEnd` |
| End of pass | read and write, any object of this map | read and write | read | read and write (this map) | this map: direct; other maps and world-thread managers: `AtTickEnd` |
| Serial step (prologue, epilogue) | read and write, any object of this map | read and write | read | read and write (this map) | as end of pass; a cross-map write here is logged once and performed, as upstream |
| World thread (end of tick, or no map update running) | anything | anything | anything | anything | anything |
| Other threads (network, CLI, SOAP, module threads) | none | none | none | none | queue with `AtTickEnd`, or use a `Synchronized` value |

An object that is not in the world (being created, or removed this tick) belongs to the task that created it or
took it out of the world, and to nobody else. An object on another map is never owned in a colour pass.
Serial-only objects inside the owned area may be read in a colour pass: everything that writes them runs serially.

## How a tick runs

A continent's loaded grids (533 yd squares) are coloured like a 2x2 checkerboard. Two grids of the same colour are
always at least one grid apart:

```
   x:  0   1   2   3
y=0    A   B   A   B
y=1    C   D   C   D
y=2    A   B   A   B
```

One tick of a continent with N > 1:

```
 serial prologue      real players' sessions and Player::Update, upstream order        1 thread
        |
 colour pass A  ---+  every A grid is a grid task, up to N at once                     N threads
                   |  a task changes objects in its grid or within half a grid
                   |  (266.7 yd) of it: its owned area; the A grids' neighbours
                   |  are B, C or D, idle in this pass
 end of pass A  <--+  RunOnOwner / AtPassEnd work, moves out of the area, merged      1 thread
        |             in grid order
 colour pass B, end of pass B
 colour pass C, end of pass C
 colour pass D, end of pass D
        |
 serial epilogue      replays with serial-only objects, serial-only creatures,        1 thread
                      their spells and events
        |
 (every map done)
 end of tick          world thread: AtTickEnd queue, map exits, remove lists,         world thread
                      world drain (cross-map frees)
```

Instances, battlegrounds and arenas keep one thread per map. One grid is always one task; a crowded grid is not
split over threads.

The end of a pass (`Map::FinishPass`) first puts the objects a task added outside its owned area (parked adds) into
their grids, then runs the queued work task by task in grid order, whichever worker ran the task. A queued body gets
its object found again by GUID (`FindObjectForDeferredOp`). Work queued by `RunOnOwner` / `RunOnOwnerAtPassEnd` is
skipped when that object has left the world this tick, unless it was queued with `Acore::MapThreading::EvenOutOfWorld`
(unlinking, ending combat, removing auras, undoing state); such a body gets the removed object and must only undo. Then it frees the corpses deleted in the pass and loads the grids
the tasks asked for.

An exception that leaves a grid task, a queued end-of-pass body or a tick-end body stops the server (`ABORT`, with a
crash dump): the work after it would be lost and its objects left half changed. The message names the map, colour
and grid, or the queued body's position in the queue, the function that queued it and its target.

Terms:
- **N**: threads per map (`MapUpdate.ThreadsPerMap`).
- **Reach**: half a grid, 266.7 yd.
- **Serial-only**: code or objects that run only in the serial prologue or epilogue: real players (a client, or a
  headless session taking every packet), creatures with a C++ AI or SmartAI rows outside the allowlist, scripted
  gameobjects, transports, objects a zone script stores.
- **Parallel-safe**: everything else; it runs in colour passes.
- **Allowlist**: the C++ tables of SmartAI types, hooks and handlers certified to run in a colour pass
  (`MapThreadingAllowlist.h`). A missing entry only costs speed.

### Which task runs an object

`Map::BuildGridTasks` places every object once per full tick, in this order (I2, I4). Units that read and write each
other every update run in one task, or all serially, never in two tasks.

| Object | Runs in | Lane reason | Unit test |
|---|---|---|---|
| Real player: a player whose session takes client packets (`WorldSession::TakesClientPackets`), a client's or a headless one with no packet interest (the classifier counts both as "real player") | serial prologue, also after a map change | `LANE_REAL_PLAYER` | `HeadlessWithoutInterest_HasRealPlayerLane` and the other `PlayerLaneTest` cases |
| Creature with a C++ AI or SmartAI rows outside the allowlist, scripted gameobject, zone-script object | serial epilogue | `LANE_SCRIPTED`, `LANE_SMART_ROWS`, `LANE_ZONE_SCRIPT` | |
| Transport and everything on it | serial epilogue | `LANE_TRANSPORT` | |
| Creature that starts a cast or channel with a cast time searching farther than a task owns | serial epilogue from then on, until its AI is set up again | `LANE_SCRIPTED` | |
| Vehicle base and passengers, nested vehicles included, when any of them is serial | serial epilogue, all of them | `LANE_VEHICLE` | |
| Controlled unit (pet, guardian, totem, charmed creature, summon) | its controller root's task when it is in the root's grid, or in the root's owned area at least 100 yd (`FOLDED_UNIT_SEARCH_REACH`, about 125 yd with the round corners) from its edge | | `IsInOwnedArea_SearchReachShrinksTheNeighbourHalf`, `Property_FoldedUnitSearchesStayInOwnedArea` |
| Controlled unit farther from its root (a charmed player too, in the serial prologue), or root of a group with a serial member | serial epilogue, the whole group | `LANE_CONTROLLER_GROUP` | `ControlledUnitFoldedLane_SerialOnlyOutOfItsRootsReach` |
| Formation member | its leader's task, under the same distance rule | | as above |
| Formation member out of its leader's reach, or leader or member in a controller group | serial epilogue, the whole formation | `LANE_FORMATION` | `FormationRunsSerially_AnyControllerRootOrMemberOutOfReach` |
| Anything else | its own grid's task: a player's grid from its position, others' from their cell | | `IsInOwnedArea_MatchesIsWritableOfThatTask` |

The rules are `Acore::MapThreading::ControlledUnitFoldedLane` and `FormationRunsSerially`; no known gaps.

### Work a colour pass hands on

Besides the generic `RunOnOwner` and replay paths, these sites hold part of their work back in a colour pass. At
one thread per map each runs in place, as upstream.

| Site | In a colour pass | Runs | Unit test |
|---|---|---|---|
| `Map::SummonCreature` | a summon whose new AI is serial-only (its lane as it will be at the end of the pass, `GetLaneReasonsAtPassEnd`), or a summoner the task may not change: `InitSummon` (the summoner's `JustSummoned`, the summon's `IsSummonedBy`) and the notification of the units around it | end of pass | `LatchedLane_VisibleAtPassEndBeforeItApplies` |
| SmartAI `SUMMON_CREATURE` | the summon's attack, when the summon is serial-only as above; the row itself counts as certified only when the summoned creature's AI would be (`IsSummonedCreatureCertified`), since its `InitializeAI` runs in the pass | end of pass, after `InitSummon` | `SummonedCreature_CertifiedOnlyWithACertifiedAI` |
| `Creature::CallForHelp` | a search wider than the reach | end of pass | |
| `CallOfHelpCreatureInRangeDo` | engaging, when the task may not change the helper or the enemy | end of pass | |
| `Creature::SendZoneUnderAttackMessage` | the message to every player of the other team | end of tick (`AtTickEnd`) | |
| SmartAI actions that write their targets | each target's write, through `RunOnTarget` in `SmartScript.cpp` (`RunOnOwner` when the task may not change it) | now, or end of pass | |
## Who needs to know what

| Contributor | Needs to know |
|---|---|
| Boss or quest script writer | Your script runs in a serial step (unless it is on the allowlist). Store `ObjectGuid` across updates, not pointers. Capturing `this` in your own events and scheduler is fine. No threading API in scripts (MT080). |
| SmartAI or DB editor | Nothing. A row whose event, action or target type is not certified, or that casts a spell searching farther than a task owns, keeps its creature in the serial lane (`LANE_SMART_ROWS`); `MapUpdate.ThreadsPerMap.Classifier` logs the serial-lane entries. A row that reaches farther than a task owns (`CALL_FOR_HELP` range, `SET_SIGHT_DIST`) keeps the whole continent on one thread, named in the startup log. That check runs once per continent at startup: `.reload smart_scripts` (and a spawn added later) is not checked again, and the reload logs an ERROR while a continent runs colour passes; restart to check new rows. |
| Spell fixer | Same as script writers. A spell script runs in the task of its spell's caster and has no allowlist ([MT-R09](#mt-r09)). An aura script with interaction hooks (proc, absorb, mana shield, split, amount, periodic) makes its owner's hits, procs and ticks leave the pass, unless it has an `Aura` entry in the named-script allowlist. |
| Core developer | The three questions and the matrix above. Predicates `CanChange`, `CanReadContainers`. Verbs `RunOnOwner`, `AtPassEnd`, `AtTickEnd`, `DeferDelete`. `ACORE_ASSERT_OWNED`, `Acore::Synchronized<T>`, the allowlist. |
| Bot developer (mod-playerbots) | Read other bots through their bot view and other units through published fields; read another unit's containers only when `CanReadContainers(unit)`. Store `ObjectGuid`, not `Unit*`. Write another bot only through `PostToBot`. World-state changes (logout, LFG, BG, group, guild, trade, loot rolls) go through `PlayerbotWorldThreadProcessor`. A packet handler whose result is used at once goes through `RunInSerialLane`. No synchronous DB queries on map threads. |
| Server owner | [Server owners](#server-owners). |

## I want to ... use ...

| I want to ... | Use |
|---|---|
| change an object that may be outside my owned area | `map->RunOnOwner(obj, fn)`: runs now if owned, else at the end of the pass with `obj` looked up again by GUID (an object of another map: at the end of the tick, on the world thread). Also by GUID, `RunOnOwner(guid, fn)`, and static, `Map::RunOnOwner(map, obj, fn)`, which runs `fn` now when `map` is null. Queued work is skipped if `obj` left the world, unless passed `Acore::MapThreading::EvenOutOfWorld` before `fn` (all one-object forms) |
| change an object that may be outside my owned area, with a second object as input | `map->RunOnOwner(obj, other, fn(obj, other))`: runs now with both as given; queued, both are looked up again by GUID, `fn` is skipped if `obj` left the world and gets a null `other` if `other` did |
| search cells further than the reach (a yell, a visibility distance override) | `IsSearchInOwnedArea(map, x, y, radius)`; when false, run the search in `RunOnOwnerAtPassEnd` or the serial step |
| make an interaction leave the pass even when I own both sides (`IsSerialInteraction`: a side carries an aura script with uncertified interaction hooks) | `map->RunOnOwnerAtPassEnd(obj, fn)`: same arguments as `RunOnOwner`, but always queued in a colour pass |
| know whether I may change an object now | `map->CanChange(obj)`; prefer `RunOnOwner`, which writes the body once |
| know whether I may only write an object's memory (a target I must not drop) | `IsWritable(obj)`: true for a serial-lane object in my owned area, whose code may still not run in the pass; `CanChange` is false for it, so a site that skips on `!CanChange` skips real players and scripted creatures. Queue the part that runs its code (an area aura reruns its targeting at the end of the pass) |
| change two objects with different owners as one operation | `map->AtPassEnd(fn)` |
| change an object on another map, or call a world-thread-only manager (game events, world states, guilds, LFG, BG queues, mail to another player, group loot rolls) | `sMapMgr->AtTickEnd(fn)` |
| free a game object, aura, spell, group, item or session | `Acore::MapThreading::DeferDelete(obj)`, never `delete` (MT001) |
| clean up links to other objects when my object dies | the type's `Unlink()`, which runs before any queued destructor; not the destructor (MT002) |
| look up a GUID inside queued work | `map->FindObjectForDeferredOp(guid)`, then check `IsInWorld()`; not `ObjectAccessor` (MT031) |
| keep a reference to an object in queued work | capture its `ObjectGuid` (MT030) |
| read another unit's position, health, power, flags, target, level or faction | `GetPublished*()`. The distance helpers between two objects (`GetDistance*`, `IsWithinDist*`, `IsInRange`, the seen side of `IsWithinSightRange`) and Position's `GetExactDist*` / `IsInDist*` (both sides) already read published positions, as does `IsInWintergrasp`; a plain `GetPositionX/Y/Z()` on another object does not, and `HasUnitState` / `GetUnitState` read a published word |
| read whether another task's gameobject is spawned, or its state | `IsPublishedSpawned()`, `GetPublishedGoState()` |
| read another unit's auras, threat list, current spell or other containers | only when `CanReadContainers(unit)`; otherwise a published scalar such as `GetCurrentSpellIdRelaxed()`, or do the work in `RunOnOwner` |
| add a container or object pointer member to a game object, Map, Group, Guild or manager | owner-only with `ACORE_ASSERT_OWNED(this)` in every mutator, or `Acore::Synchronized<T>`, and say which with a tag from `ProtectionTags.h` before the declaration: `ACORE_OWNER_ONLY`, `ACORE_LINK_LOCKED`, `ACORE_WORLD_THREAD_ONLY` or `ACORE_SERIAL_ONLY` (MT010) |
| iterate a container that several tasks write | `auto locked = member.Lock();` and iterate `locked`; no game code while it is held |
| walk the units that have a unit on their threat list | `GetThreatMgr().GetThreatenedByMe()`, a copy made under the unit's link lock; `GetThreatenedByMeList()` only outside a colour pass (asserted). Other units' threat lists add and remove these references from their own tasks, so this map is the one threat link guarded by a lock rather than owner-only; the threat and online state read through it may be one update old |
| add a static or a `mutable` member of a shared template | `Acore::Synchronized<T>`, written only on the world thread outside map updates, or moved into an object; in scripts, into the AI class (MT020) |
| walk a group's members | `group->LockedMembers()`, then resolve each GUID; never call game code under `GetLock()` (MT090) |
| call a `WorldSession::Handle*` handler from outside `Handlers/` | queue the packet for the session, or `RunInSerialLane` in the module (MT050) |
| change another bot (module) | `PostToBot(guid, fn)` (MT070) |
| let a SmartAI type, script or hook run in colour passes | an allowlist row ([The allowlist](#the-allowlist)) with a reason, evidence and the commit it was certified at (MT060) |
| run code as if inside a grid task, in a unit test | `Acore::MapThreading::ScopedColourPass(map, colour, gridX, gridY)`, and `SetViolationSink` to collect hits |
| reproduce a violation in a debugger | `MapUpdate.ThreadsPerMap.Emulate = 1` with `MapUpdate.ThreadsPerMap.OnViolation = "Stop"` |
| find code that depends on update order | `MapUpdate.ThreadsPerMap.ShuffleSeed` |
| keep a server up after a violation | `MapUpdate.ThreadsPerMap.OnViolation = "Degrade"`, or `MapUpdate.ThreadsPerMap = 1` |

## The allowlist

`src/server/game/Maps/MapThreadingAllowlist.cpp` lists what may run inside a colour pass. Anything not listed, or
listed as `UNCERTIFIED`, runs in a serial step; a missing row costs speed only. Every row has a scope (`Self`,
`OwnedArea`, `AnyDistance`; `World` is never certified), a one-line reason, evidence (`Suite.Name` of a unit test,
`review:<what was read>` or `stress:<commit>:<summary>`) and the short commit hash it was certified at. A
`static_assert` rejects a duplicate row or a missing field, and mt-check flags one (MT060).

| Table | What a row certifies | Notes |
|---|---|---|
| `SmartActionEntries`, `SmartEventEntries`, `SmartTargetEntries` | one SmartAI action, event or target type | A creature or gameobject runs in colour passes only when every row of its script is certified, with the timed action lists it starts (two lists deep; a random range of 64 ids or more is not). A row that casts a spell searching farther than about 187 yd is not. A `SUMMON_CREATURE` row needs the summoned creature's AI certified (`IsSummonedCreatureCertified`); a `SUMMON_GO` row needs the gameobject's AI, and its linked trap's, certified and refuses a static transport (`IsSummonedGameObjectCertified`). A spell that summons a creature or gameobject, cast by a row, a cross cast or a creature template (or a spell they trigger), needs the same of what it summons; the summon's AI starts in the caster's task. An action that changes its targets does it through `RunOnTarget` in `SmartScript.cpp`. |
| `NamedScriptEntries` | a creature or gameobject `ScriptName` (`Creature`, `GameObject`), or an aura script with interaction hooks (`Aura`) | A certified script uses no threading API: it changes only its own object, or others through core calls that already go to their owner (quest credit through `RunOnOwner`). |
| `ScriptEntries` | a ScriptMgr script, by `GetName()`, for one hook or `ANY_HOOK` | Needed for a script that enables a hook the hook tables mark `ColourPass`. A module adds its own table with `ScriptMgr::AddMapThreadingScriptAllowTable`. Names are checked at startup. |
| hook tables (`AllCreatureHookEntries`, ...) | where each hook of a script type can fire: `ColourPass`, `Serial` or `WorldThread` | One row per hook, in enum order; a new hook needs a row. |

To add a row: read the code the type or script runs at the current commit, write what it changes and reads in the
reason, fix any change to another object first (it must go through `RunOnTarget` or `RunOnOwner`), and put that commit
in the row. Then record its fingerprint (below).

### Certificate fingerprints

A row stays true only while the code it was read from stays the same. `apps/codestyle/mt-certs.lock` holds a hash
of each certified row's anchor, with comments and whitespace removed, and mt-check rule MT061 compares it with the
working tree on every run (all rows, not only changed lines). The module keeps its own lock.

| Row | Anchor |
|---|---|
| SmartAI action, event, target | its case block in `SmartScript::ProcessAction`, `ProcessEvent` or `GetTargets` (labels that share a block share it), and the functions of `SmartScript.cpp`'s unnamed namespace it calls (`RunOnPlayer`, `CastIfAuraNotPresentAtPassEnd`, ...) |
| `ScriptEntries`, `NamedScriptEntries`, the module's table | the script's class (or `<name>AI`) and its out-of-line member functions |
| hook rows | the functions that call the `ScriptMgr` functions raising the hook (by name, so overloads count together) |
| `Foundation` and extra anchors | functions listed in `apps/codestyle/mt-certs.anchors`: the routing every row relies on (`RunOnTarget`, `RunOnOwner` and its queue, `AtPassEnd`, `FinishPass`), and the core functions a row's evidence names (`Creature::CallForHelp`, `Player::RewardPlayerAndGroupAtEvent`, ...) |

It sees edits to the anchor text, not changes deeper in the functions an anchor calls; list a callee in
`mt-certs.anchors` to cover it. A row whose anchor is empty (a hook no core code calls, a type without a case label)
records that, and goes stale when a caller or label appears. Those deeper changes stay covered by the runtime checks of a checks build.

```
python apps/codestyle/mt-check.py --certs                      # every certificate, and that git keeps their commits
python apps/codestyle/mt-check.py --certs --show KEY           # what changed in KEY's anchor since it was read
python apps/codestyle/mt-check.py --certs --recertify KEY...   # after reading it: record the anchor as read at HEAD
python apps/codestyle/mt-check.py --certs --since REF          # certificates to read again since REF
```

When MT061 fires, read the change with `--show`. If the row's reason and evidence still hold, `--recertify` it (the
lock changes, the C++ row and its `certifiedAt` stay, no rebuild). If not, fix the code, or mark the row `UNCERTIFIED`
(costs speed only; a refused script row can keep a whole continent on one thread). Before finishing an upstream merge,
run `--certs --since <the commit before the merge>` and read every certificate it lists. A `certifiedAt` commit that
is not an ancestor of `HEAD` needs a `cert-keep/<hash>` tag, or a `git gc` can lose it; `--certs` reports one without.

## Server owners

Options in `worldserver.conf`:

| Option | Meaning |
|---|---|
| `MapUpdate.ThreadsPerMap` | Threads per continent. 1 (the default) is upstream behaviour. Read at startup. |
| `MapUpdate.ThreadsPerMap.Maps` | Continent ids that use more than one thread, for example `"0,1,530,571"`. Empty means every continent. Read at startup. |
| `MapUpdate.ThreadsPerMap.OnViolation` | What a broken rule does: `Report` logs the first 20 hits per rule and site, then a hit from a caller stack not logged yet (up to 100 per site), and counts the rest; `Degrade` logs at ERROR and runs that map on one thread from its next update (the bad change has already happened and may have corrupted memory); `Stop` stops the server with a crash dump. Reloadable. |
| `MapUpdate.ThreadsPerMap.Emulate` | Runs the four colour passes and every check on one thread, whatever `MapUpdate.ThreadsPerMap` says. Uncertified script hooks do not keep a continent on one thread here, so their MT-R08 hits show. For developers; slower. Read at startup. |
| `MapUpdate.ThreadsPerMap.ShuffleSeed` | Shuffles grid and queue order to surface order dependence; 0 keeps the fixed order. For developers. Read at startup. |
| `MapUpdate.ThreadsPerMap.Classifier` | Counts what a continent updated in colour passes runs outside them and why, and logs it once a minute: serial-lane objects by reason and entry, the prologue and epilogue, queued work by kind (owner ops, interaction replays, pass-end ops, other-map ops, owner ops whose owner had not run yet), frees by type, and the swings, procs, periodic ticks and spell hits that left a pass by cause (a side in the serial lane, a side outside the owned area, or an aura script without an allowlist entry, with the top spell ids). Off by default. On continents with one thread it only logs each continent's update time once a minute, for comparison. Read at startup. |

At startup, the `maps.threading` log category prints one line per continent with its thread count and the reason
for any fallback to one thread: not listed in `MapUpdate.ThreadsPerMap.Maps`; a config value
(`CreatureFamilyAssistanceRadius`, `MonsterSight`, `MaxGroupXPDistance`) or spawn content (a SmartAI
`CALL_FOR_HELP` range or `SET_SIGHT_DIST`, an `ArcherAI` or `TurretAI` sight) that changes objects farther than a
task owns; or a script that enables a colour-pass hook without a certified allowlist row. Violations, slow and stuck
passes and the per-minute stats lines use the same category.

The check runs when the map system starts ("Starting Map System"), after spawns, spells and SmartAI rows have loaded.
A continent that something creates earlier, such as the zone lookup for a guild member saved without a zone, stays on
one thread until then, and its line comes at that point.

`.debug threading violations` (console too) lists every rule and site broken since startup with its hit count,
busiest first; the stacks are in that log.

`.debug threading status` (console too) prints one line per continent created so far:
`Map <id> (<name>): configured=<N> effective=<N> reason=<reason>`, followed by the first three culprits (config key,
`smart_scripts` row or creature AI, script name) and how many more there are. The reason is `granted`, `emulated`,
`not listed in MapUpdate.ThreadsPerMap.Maps`, `far write reach beyond a grid task's owned area` or
`uncertified colour-pass scripts`. Each continent keeps its first ten culprits, as the startup lines above log its
first ten reaches (then a count of the rest) and all its scripts.

With `MapUpdate.ThreadsPerMap` > 1 the server also prints, with the default logging:

- after `World Initialized`, a summary block at INFO in `server.loading`: `Threads per map (MapUpdate.ThreadsPerMap =
  <N>), <n> continents created so far:`, then one `configured=… effective=… reason=…` line per continent;
- every 30 minutes, from the world thread, an ERROR in `maps.threading`: `Still on one thread: Map <id> (<name>):
  configured=<N> effective=1 reason=<reason>: <first culprits>` for each continent that a far write reach or an
  uncertified script left on one thread. A continent left out of `MapUpdate.ThreadsPerMap.Maps` or emulated is a
  setting, so it does not warn.

Continents are created on first use, so the summary and the command list only the continents created so far; a
continent created later records itself and joins the periodic warning. The new lines never contain `1 thread:` or
`<N> threads`, so a search for those finds only the per-continent decision lines. A continent that
`MapUpdate.ThreadsPerMap.OnViolation = Degrade` dropped to one thread while running still shows its startup record.

A violation line ends in `Stack +off +off ...`: return addresses as offsets into worldserver. On Windows they are
relative to the image base: load `worldserver.exe` with its `.pdb` (dbghelp `SymLoadModuleEx` at any base) and look up
base + offset. On Linux (checks builds only, see below) they are addresses in the ELF file:
`addr2line -f -C -i -e worldserver 0x<offset - 1>` against the same unstripped binary. Keep a copy of the binary that
wrote the log. A frame outside worldserver prints `?`. The mod-playerbots bot-perf plans folder (local, not in the
repository) has `bot-perf.symbolize_offsets.py LOG [FILTER] [EXE]`, which does both (an `EXE` not ending in `.exe` is
read as a Linux ELF) and prints each distinct stack once with its count.

To turn the feature off, set `MapUpdate.ThreadsPerMap = 1` and restart.

## Checked surface

### At runtime

These checks run while a colour pass runs, in every build. Until the first colour pass of any map they cost one
load per checked call, so a server with `MapUpdate.ThreadsPerMap = 1` pays nothing else. A hit is handled as
`OnViolation` says.

- Update-field setters: `Object::Set*Value` and friends on a world object ([MT-R01](#mt-r01)).
- Container accessors and mutators of units and players: aura maps and applications, attackers, minions, charm,
  shared vision, spell cooldowns, visibility references, transport passengers ([MT-R01](#mt-r01)).
- `MotionMaster` (mutate, expire, clean, delete) ([MT-R01](#mt-r01)).
- `CombatManager` and `ThreatManager` references ([MT-R01](#mt-r01)).
- `Spell::prepare` on a caster the task does not own ([MT-R01](#mt-r01)).
- Sub-object getters of a unit the task may not read (`CanReadContainers` false): `GetCharmInfo`, `GetCurrentSpell`,
  `GetMotionMaster`, `GetVehicleKit` (`ACORE_ASSERT_READABLE`, reported as [MT-R01](#mt-r01)).
- AI accessors (`Unit::GetAI`, `Creature::AI`, `GameObject::AI`, `AIM_Initialize`) on an object the task may not
  change or that is in the serial lane ([MT-R04](#mt-r04)). Queries that change nothing (visibility's
  `CanBeSeen`, `CanSeeAlways` and `CanAlwaysBeDetectable`, and `Creature::IsEngaged`) use the unchecked `AIForQuery`.
- `EventProcessor::AddEvent` on an object the task does not own ([MT-R05](#mt-r05)).
- `Map::DoForAllPlayers` ([MT-R06](#mt-r06)).
- `Cell::Visit` whose box (centre +- radius) leaves the task's owned area ([MT-R07](#mt-r07)).
- ScriptMgr hook dispatch (`CALL_ENABLED_HOOKS*`, and `ExecuteScript` and friends for the script types without a hook
  enum) of a hook that no certified allowlist entry covers, or that the hook table says never fires in a colour pass
  ([MT-R08](#mt-r08)). The answer for each hook is worked out at startup, so a dispatch looks up one entry.

The spell and aura `CallScript*` loops are not checked against the allowlist: a unit's own aura hooks run in the colour
pass by design, and spell scripts have no allowlist kind, so "a script not on the allowlist" does not mark a broken rule
there. Builds with `MAP_THREAD_CHECKS` check whom such a hook runs for instead ([MT-R09](#mt-r09), below). Aura
scripts also follow one rule at their choke points: periodic ticks that act on a far caster run where the
caster is updated (`RunTickOnCaster`), procs are deferred, and the After apply / After remove handlers of an aura whose
caster is another unit the grid task may not change run at the end of the pass, or of the tick for a caster on another
map (`Aura::CallScriptAfterEffectHandlers`, rule `AuraScriptWaitsForPassEnd`, unit test
`AuraScriptWaitsForPassEnd_OnlyForAFarCasterInAGridTask`). The On apply / On remove handlers still run in place,
because they can prevent the default effect.

A deferred proc runs after its `Spell` may be freed, so it carries a copy of what the proc checks read from the spell
(`ProcSpellFacts`: spell info, the aura that triggered it, triggered / item-cast / procs-disabled flags, cast time,
original target, the spell-mod auras it used). Proc checks and scripts read the spell through the `ProcEventInfo`
accessors (`HasProcSpell`, `GetProcSpellInfo`, `IsProcSpellTriggered`, `IsProcSpellModifiedBy`, ...), which take the
live spell when there is one and the copy otherwise; `GetProcSpell()` is null in a deferred proc. Unit tests:
`ProcSpellFactsTest`.

A cast whose original caster (the caster of the aura that triggered it) is a unit the grid task may not change has
every hit deferred to the end of the pass (`Spell::IsOutsideTaskArea`). Its cast-phase and finish-phase procs on that
original caster go there too, even when it hits nothing: the cast-phase procs are queued before the hits, and the
finish phase runs after the last of them (`Spell::QueuePassEndOp`, `RunPostponedFinish`). These procs keep the live
spell.

Builds with CMake `MAP_THREAD_CHECKS` (`ON`, or `DEBUG` for the Debug configuration only, the default) add:
- the delete backstop: a world object freed with `delete` while a map update runs is logged, and its destructor
  checks it was released through `DeferDelete` or never entered the world;
- the serial-step log of changes to another map's objects ([MT-R03](#mt-r03));
- the lock-tier order checks, and the world-thread checks of session teardown;
- stack capture for violation lines on Linux (Windows builds always capture them);
- a log line for a unit with a controller, vehicle or formation but without the matching link the grid task builder
  reads;
- the visibility diagnostics, which `MAP_THREAD_CHECKS_SV` also compiles into other builds;
- the spell and aura script hook checks ([MT-R09](#mt-r09)): a spell script hook dispatched in a colour pass for a
  spell whose caster the task does not own, or, in the effect target hooks, whose unit or gameobject target it does not
  own; an aura script hook for an aura whose owner, or the target of the application it runs for, the task does not
  own. Checked where every hook is dispatched (`SpellScript::_PrepareScriptCall`, `AuraScript::_PrepareScriptCall`).

Everything else is not checked at runtime. A plain member write on an object the task does not own, outside the
functions above, is found only by ThreadSanitizer or AddressSanitizer runs, and only for content those runs reach.
`grep -rn ACORE_ASSERT_OWNED src` lists the checked functions in your tree.

### Statically: mt-check

`apps/codestyle/mt-check.py` runs inside `apps/codestyle/codestyle-cpp.py` (quick tier, regex, no build needed). It
checks the lines changed since the base ref; existing hits are listed in `apps/codestyle/mt-check.baseline` and
`mt-statics.baseline`. The full tier (`--full -p <build dir>`) uses libclang over `compile_commands.json`.

```
python apps/codestyle/mt-check.py --quick --base intramap-v2-start
python apps/codestyle/mt-check.py --quick --root <module checkout>
```

| Rule | Tier | Flags | Invariant |
|---|---|---|---|
| MT001 | quick, full | `delete` of a game-object type outside `DeferDelete` (core and module; scripts exempt) | I6 |
| MT002 | quick | a destructor of a game-object type reaching another game object | I6 |
| MT010 | quick | a new container or raw game-object pointer member in a game-object class, Map, Group, Guild, CreatureGroup, a singleton or a module manager, unless owner-only, `Synchronized` or tagged (`ProtectionTags.h`) | I9 |
| MT020 | quick | a new mutable static, or a `mutable` member of a shared template | I9 |
| MT030 | quick, full | a queued, event or DB-callback lambda capturing a game-object pointer, by reference, or `this` into another object's queue | I7 |
| MT031 | quick, full | an `ObjectAccessor` lookup inside a queued body | I7 |
| MT050 | quick | a `WorldSession::Handle*` call outside `src/server/game/Handlers` and `RunInSerialLane` | I2 |
| MT060 | quick | an allowlist entry without a reason, evidence or certified commit | I2 |
| MT061 | quick | a certified allowlist row whose anchor code changed since it was read ([Certificate fingerprints](#certificate-fingerprints)) | I2 |
| MT070 | quick | a use of another bot's `PlayerbotAI` outside the bot view or `PostToBot` (module) | I5 |
| MT080 | quick | threading API used under `src/server/scripts/` | I11 |
| MT090 | quick | a walk of a group's member list without the group lock | I10 |
| MT100 | none yet | a non-const call through another game object's pointer in code reachable from a colour pass | I2 |

Suppress a hit on the same line or the line above, with a reason:

```cpp
// mt-check: allow MT020 every access holds ViolationLock
```

`apps/codestyle/mt-error-ids.py` checks that every error ID in the code table has a section below.

## Error IDs

Error IDs are `MT-Rnn`. They are declared in one table in code (the `RULE_*` constants in
`src/server/game/Maps/MapThreading.h`), and every message names one. Each ID has a section here; the check above
fails the codestyle run when one is missing.

| ID | What happened | Invariant |
|---|---|---|
| [MT-R01](#mt-r01) | A task changed an object it does not own | I2 |
| [MT-R03](#mt-r03) | A map update changed an object on another map | I8 |
| [MT-R04](#mt-r04) | A task took the AI of an object it may not run code of | I2 |
| [MT-R05](#mt-r05) | A task added an event to an object it does not own | I2 |
| [MT-R06](#mt-r06) | A task walked every player of a map | I2, I5 |
| [MT-R07](#mt-r07) | A task searched cells beyond its owned area | I5 |
| [MT-R08](#mt-r08) | A task ran a script hook not certified for colour passes | I2, I11 |
| [MT-R09](#mt-r09) | A task ran a spell or aura script for an object it does not own | I2 |

### MT-R01

**A task changed an object it does not own.**

A grid task in a colour pass called a checked function on an object outside its owned area (more than half a
grid from the task's grid), or on an object of another task. Another thread may be changing the same object at
the same moment.

The message gives the map, the colour pass, the task's grid, the object's grid, the distance from the task's grid
against the 266.7 yd reach, the function that made the change, the git revision, and a stack (worldserver offsets:
image-base relative on Windows, ELF addresses on Linux builds with `MAP_THREAD_CHECKS`; empty elsewhere). To read the
stack, see [Server owners](#server-owners). The same rule ID is used for a read of a sub-object (current spell,
motion master, vehicle kit, charm info) of a unit the task may not read.

This is a missing threading rule, not a script bug. What to do:
- **Server owner:** set `MapUpdate.ThreadsPerMap.OnViolation = "Degrade"` to keep the server up (the map drops to
  one thread), or `MapUpdate.ThreadsPerMap = 1`. Report the message with its stack.
- **Developer:** find the first frame outside the checked function. That code changes another object directly.
  Route the change through `RunOnOwner` (one object) or `AtPassEnd` (two objects with different owners), or, if it
  is an interaction, make it replay. Reproduce with `MapUpdate.ThreadsPerMap.Emulate = 1` and
  `OnViolation = "Stop"`.

### MT-R03

**A map update changed an object on another map.**

Another map updates on its own thread at the same time, so the change races with that map's update.

- **In a colour pass** this is a violation like MT-R01 and is handled as `OnViolation` says (report, degrade or
  stop).
- **In a serial step** (end of pass, prologue, epilogue) the change is performed, as upstream does with
  `MapUpdate.Threads > 1`, and logged once per site in the `maps.threading` category. It never degrades the map or
  stops the server.

What to do:
- **Server owner:** nothing is needed for the serial-step log. For a colour-pass hit, as MT-R01.
- **Developer:** move the change to the world thread with `sMapMgr->AtTickEnd(fn)`, capturing the object's GUID.
  Reads of another map's objects go through published fields only.

### MT-R04

**A task took the AI of an object it may not run code of.**

A grid task in a colour pass called `Unit::GetAI`, `Creature::AI`, `GameObject::AI` or `AIM_Initialize` on an object
outside its owned area, or on one in the serial lane (a script not on the allowlist, a real player, a transport, a
zone-script object, or a member of such an object's vehicle, controller group or formation). An AI is a pointer to
code, so nothing can be queued in its place: the code it runs may change objects of other tasks, or belong to a script
that only runs in serial steps. The message says whether the object is in the serial lane.

What to do:
- **Server owner:** as MT-R01.
- **Developer:** find the first frame outside the accessor. Queue the call for the object's owner with `RunOnOwner`,
  or for the end of the pass with `AtPassEnd` when it is an interaction between two objects. A call that only asks
  the AI something and changes nothing, like visibility's `CanBeSeen`, uses `AIForQuery`.

Calls that already go to the owner this way: a creature's line-of-sight and stealth-alert reactions to a unit that
moves near it (`CreatureUnitRelocationWorker`), and a summoner's `SummonedCreatureEvade`, `SummonedCreatureDespawn`
and `SummonedCreatureDies`. They run at the end of the pass, in the same tick; the summon they name may have left
the world by then (it is found among the objects removed this tick).

### MT-R05

**A task added an event to an object it does not own.**

A grid task in a colour pass added a `BasicEvent` to the `m_Events` of an object outside its owned area. The object's
owner may be running its events, or adding its own, at the same moment.

What to do:
- **Server owner:** as MT-R01.
- **Developer:** add the event from the owner: `RunOnOwner(obj, ...)` with a body that calls `m_Events.AddEvent`. An
  object's own events, and those of objects in the owned area, need nothing.

### MT-R06

**A task walked every player of a map.**

A grid task in a colour pass called `Map::DoForAllPlayers`. The players stand in every grid of the map, most of them
owned by other tasks, so neither the walk nor what it does to each player is safe.

What to do:
- **Server owner:** as MT-R01.
- **Developer:** move the walk to the end of the pass (`AtPassEnd`) or to a serial step. Code that only needs the
  players nearby searches the owned area instead.

### MT-R07

**A task searched cells beyond its owned area.**

A grid task in a colour pass ran a grid search (`Cell::Visit`, through `Cell::VisitObjects` and the searchers) whose
box, the centre plus and minus the radius, does not lie wholly in the task's owned area: its grid and half a grid
(266.7 yd) around it. The cells beyond belong to other tasks, which may be adding, moving or removing objects there at
the same moment. A search of another map's cells is reported the same way.

The message gives the centre, the radius and the task's grid.

What to do:
- **Server owner:** as MT-R01.
- **Developer:** a search wider than the reach (a large radius, or a centre near the edge of the owned area) cannot
  run in a colour pass. Run it at the end of the pass (`AtPassEnd`) or in a serial step, or keep the radius inside the
  reach. A map whose content needs such searches stays on one thread.

Searches that already leave the pass this way:
- `WorldObject::UpdateObjectVisibility` of an object whose visibility distance override is above the reach, and the
  delayed relocation event of such a unit, of one that shares its vision, or of one that left the task's grid;
- a creature text heard further than the reach (a yell): sent at the end of the pass;
- a bot's far-visible pass (`VisitFarVisibleObjects`) is capped by `CapSearchRadius`: in a colour pass a bot (a
  headless session with a packet interest; one without takes object updates and updates in the prologue) tracks
  far-visible objects up to about 187 yd (`WidestSearchInOwnedArea`) instead of 400 yd, and less when it stands
  outside its task's grid (down to 0 at the edge of the owned area). Real players update in the serial prologue and
  keep 400;
- the `OnPlayerAfterUpdate` hook (bot AI) of a player whose own update carried it so far out of its task's grid (a
  flight over a long tick) that a 100 yd search around it (`FOLDED_UNIT_SEARCH_REACH`) leaves the owned area: the
  hook runs at the end of the pass;
- a spell whose nearest-target search (over its range) or area search (over its radius) is wider than about 187 yd,
  itself or in a spell it triggers: a creature with such a template spell, or SmartAI rows that cast one, runs in the
  serial lane (`LANE_SCRIPTED`, `LANE_SMART_ROWS`), worked out once when its AI is set up. A missile whose
  destination comes only from a nearest-entry search counts too when the spell it triggers searches around that
  destination: a search that found nothing leaves the destination at the map origin;
- a SmartAI row whose target (range, distance and closest types, including a `CROSS_CAST`'s casters) or event
  (`FRIENDLY_HEALTH`, `FRIENDLY_IS_CC`, `FRIENDLY_MISSING_BUFF`, `FRIENDLY_HEALTH_PCT`, `DISTANCE_CREATURE`,
  `NEAR_PLAYERS`, `NEAR_UNIT`) searches wider than about 187 yd: the creature or gameobject runs in the serial lane
  (`LANE_SMART_ROWS`). `PLAYER_WITH_AURA` searches over its first parameter, the spell id, so it nearly always counts.
  A row's conditions (`CONDITION_NEAR_CREATURE`, `CONDITION_NEAR_GAMEOBJECT`) are not measured.

### MT-R08

**A task ran a script hook not certified for colour passes.**

A grid task in a colour pass dispatched a ScriptMgr hook that is not cleared to run there. The message names the
script type and hook, and either the scripts that enable it without a certified allowlist entry, or that the hook
table (`MapThreadingAllowlist.cpp`) classifies the hook as serial or world-thread only, or that the script type has
no classification at all. Such a script was written for one thread: it may change any object, or a manager, from
inside the pass.

With threads, a script that enables a colour-pass hook without a certified entry keeps every continent on one thread
(the startup report names it), so outside `MapUpdate.ThreadsPerMap.Emulate` this means the hook table is wrong: the
hook fires in a colour pass after all.

What to do:
- **Server owner:** as MT-R01.
- **Developer:** for a misclassified hook, correct its row in the hook table (and the scripts that enable it then need
  entries), or move its call site out of the pass (`AtPassEnd`, a serial step). For a script without an entry under
  `Emulate`, certify it with an allowlist entry and evidence, or leave it uncertified: then continents stay on one
  thread.

### MT-R09

**A task ran a spell or aura script for an object it does not own.**

Checked in builds with `MAP_THREAD_CHECKS` only. A spell script runs in the grid task that updates its spell's caster,
an aura script in the one that updates its aura's owner, and a hit or aura application on an object of another task
leaves the pass (the spell hit replay, the deferred procs and ticks). A grid task in a colour pass dispatched a spell
script hook for a spell whose caster it does not own (or, in an effect launch-target or hit-target hook, whose target it
does not own), or an aura script hook for an aura whose owner, or the target of the application it runs for, it does
not own. Spell scripts have no allowlist, so the script may change that object, or others near it, while their own
task runs.

The message names the hook (its `SpellScriptHookType` or `AuraScriptHookType` value), the script, the spell id and the
object. The hit hooks (before hit, on hit, after hit) are checked for the caster only: the spell's target pointers may
still hold an earlier target there.

What to do:
- **Server owner:** as MT-R01.
- **Developer:** find the first frame outside the script call. The core reached the spell or aura from the wrong task:
  make that path leave the pass (`RunOnOwner`, `AtPassEnd`, a hit or proc replay) like the existing ones.

## Appendix: v1 and v2 names

| v1 | v2 |
|---|---|
| parallel phase, phase | colour pass |
| `Map::IsParallelPhase()` | `Map::InColourPass()` |
| `MapThreading::InParallelPhase()` (thread context) | `Acore::MapThreading::InColourPassTask()` |
| `Map::_parallelPhase` | `Map::_inColourPass` |
| `Map::_phaseTasks` | `Map::_colourTasks` |
| `Map::GetPhaseScratch()`, `Map::FinishPhase()` | `Map::GetPassScratch()`, `Map::FinishPass()` |
| `Map::CanWriteNow(obj)` | `Acore::MapThreading::CanChange(obj)` (one test; the map member is removed) |
| module `PlayerbotAI::CanWriteNow(obj)` | `PlayerbotAI::CanChange(obj)` |
| `MT_ASSERT_WRITABLE(obj)` | `ACORE_ASSERT_OWNED(obj)` |
| `MT_ASSERT_READABLE`, `MT_ASSERT_FIELDS_WRITABLE`, `MT_FIELDS_CHECKED` | `ACORE_ASSERT_READABLE`, `ACORE_ASSERT_FIELDS_OWNED`, `ACORE_FIELDS_CHECKED` |
| `MT_CHECK_SERIAL_CROSS_MAP_WRITE`, `MT_PAIR_LOCKED_WRITE_SCOPE` | `ACORE_CHECK_SERIAL_CROSS_MAP_WRITE`, `ACORE_PAIR_LOCKED_WRITE_SCOPE` |
| `Map::DeferToPhaseEnd(fn)` | `Map::AtPassEnd(fn)` (`DeferToPhaseEnd` is removed) |
| `if (CanWriteNow(obj)) { ... } else RunOnOwner(obj, ...)` | one `RunOnOwner(obj, fn)` call |
| `RunOnCaster` (aura effects) | kept: a file-local adapter over `Map::RunOnOwner` (null caster, `Unit` cast) |
| namespace `MapThreading` | namespace `Acore::MapThreading` |
| serial step after a phase | end of pass |
| conf.dist "four phases" | four colour passes |
| K (threads per map) | N |
| module `CanReadNow(obj)` (read and write guard) | `CanReadContainers(obj)` (read test only) |
| `Value<Unit*>` in bot values | `Value<ObjectGuid>` |
