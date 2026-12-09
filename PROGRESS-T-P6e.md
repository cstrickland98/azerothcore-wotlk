# T-P6e progress (temporary; deleted at the end)

Design: plans repo `rewrite/rewrite.P6-FIXTURE.md` section 7 (A1-A4), 9.0, 9.0a, 9.0b.
Harness: fork `github.com/cstrickland98/AzerothGhost` `wn/fixture` 526bc52.

Static count: tests that run with no characters/world SQL (state and spawns from a backend),
per step; prediction in parentheses. "no-store" = runs with neither state nor spawns store.

| Step | Commit | noRaw (pred.) | no-store | raw | sql-tagged |
|---|---|---:|---:|---:|---:|
| A1 | pin to the fork | 141 (141) | 85 | 25 | 0 |
| A2 | drop 4 of 5 OpenWorldDB workarounds (trap_los moves to A3c: clearSpot reads bot.WorldDB) | 144 (144) | 85 | 22 | 0 |
| A3a | quests rewarded via Fx (adds internal/fixtures/store.go) | 146 (146) | 85 | 20 | 0 |
| A3b | spells, cooldowns via Fx | 148 (148) | 85 | 18 | 0 |
| A3c | instance binds, achievements, spawn lookups via Fx; trap_los workaround dropped here | 152 (152) | 85 | 14 | 0 |
| A3d | online+auras, ShiftLogoutTime, inventory slots, trade fallback dropped | 156 (156) | 85 | 10 | 0 |
| A3e | guild membership via Fx; accounts via Fx.Accounts | 157 (157) | 85 | 9 | 0 |
| A3f | spikes: NewScenario OwnAccounts, spikes_accounts deleted | 159 (159) | 85 | 7 | 0 |
| A4 | 7 oracle-only tests tagged sql + RequireSQL; README inventory | 159 run, 7 filtered by E2E_SKIP_TAGS=sql | 85 | 7 | 7 |
