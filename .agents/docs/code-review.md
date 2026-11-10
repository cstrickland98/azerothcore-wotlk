# Code review

Reviewing a changeset or PR, your own before submission or a contributor's. The task-scoped docs
(`cpp-guidelines.md`, `sql-guidelines.md`, `cpp-scripts.md`) apply as a checklist to every changed
line, not as background reading.

- A posted review carries findings only: no summary, no praise. Nothing to report means one line
  saying so.
- Label `To Be Merged` only on a merge-ready PR, approved or not; remove `Ready to be Reviewed` in
  the same step.
- A finding names what is wrong, why it matters and the fix, on the offending line. Findings are
  bugs, crashes, lifetime and memory errors, data-integrity problems, injection, and violations of
  a rule written down in AGENTS.md or `.agents/docs/`; taste no rule covers is not a finding.
- Review codestyle on every changed line, even when style is not the change's subject. Run both
  linters and report violations as findings: `python apps/codestyle/codestyle-cpp.py` and
  `python apps/codestyle/codestyle-sql.py`.
- Title and description follow the [commit message guidelines](https://www.azerothcore.org/wiki/commit-message-guidelines):
  the title says what the change does, in the imperative (`Correct X loot`); the symptom belongs in
  the description, not the title.
- Prefer data over code: when a C++ or script change is also achievable through world DB data
  (SmartAI, conditions, templates), flag the DB-only alternative (see `cpp-scripts.md`).
- Never take a claim as fact, neither the PR description's nor a comment's. Verify game-data
  claims (spell/creature/quest ids, mechanics) against the world DB, DBC data, or cited sources;
  verify "fixed in the latest push" against the current diff.
- When a change touches control flow (early returns, new branches, removed guards), trace the
  states it can leave behind (null, empty, fall-through) into every consumer of them — including
  unchanged lines the new flow now reaches — and verify what runs when an acquire/attack/GetX
  call leaves a null result, not just what enables it.
- Check the change is still needed against current `master`: the surrounding code may have moved,
  or another change may have landed the same fix.
- On an existing PR, walk every discussion item one by one, bot reviews included: what was raised,
  whether it was answered, and whether it still applies to the current head. Never skip one
  because it looks resolved, old, or minor; this walk overrides any read-comments-lightly default
  of the reviewing skill. `gh pr view` misses review bodies and inline threads; pull all three:

  ```
  gh api repos/azerothcore/azerothcore-wotlk/issues/<N>/comments --paginate  # conversation comments
  gh api repos/azerothcore/azerothcore-wotlk/pulls/<N>/reviews --paginate    # review verdicts + bodies
  gh api repos/azerothcore/azerothcore-wotlk/pulls/<N>/comments --paginate   # inline comments
  ```

## Threading

For a diff that touches code that can run inside a map update (entities, spells, AI, movement, combat, maps,
grids, `Maps/MapThreading*`), check against `.agents/docs/systems/map-threading.md` and `doc/MapThreading.md`:

- One-thread behaviour and cost unchanged: new work is compile-time cheap or gated on a per-map constant or
  `InColourPass()`.
- A write to another object either is provably owned (`CanChange`) or goes through `RunOnOwner`, `AtPassEnd` or
  `AtTickEnd`; a two-object interaction is not half-applied in a colour pass.
- Queued lambdas capture values and GUIDs only; lookups inside them use `FindObjectForDeferredOp`, not
  `ObjectAccessor`.
- No `delete` of a game-object type; destructors touch only their own memory, cross-object cleanup is in `Unlink()`.
- New containers on shared objects are owner-only (`ACORE_ASSERT_OWNED`) or `Acore::Synchronized<T>`; new statics
  are synchronized, world-thread-only, or moved into an object.
- No game code (AI calls, hooks, packets) under a lock; group members walked through `LockedMembers()`.
- No threading API under `src/server/scripts/`.
- Every `// mt-check: allow` carries a real reason; a new error ID has its section in `doc/MapThreading.md`.
- `codestyle-cpp.py` (which runs `mt-check.py --quick` and `mt-error-ids.py`) passes.
