# World seed: skip the re-send on cross-level transitions

Decision (2026-08-09): the seed is sent only when the peer builds a **fresh world** after the
LOAD_LEVEL. A cross-level transition is not that — the peer's local `ChangeLevel` autosave already
persists every seed entry — so its re-send is dead weight, removed here. The alternative
(location-scoped serving) was investigated and rejected (§3).

Motivation: `xrr_dyn_anomaly_seed_migration.md` is about to move dynamic anomalies into the seed,
growing it well past the current ~1157 entries / ~600 KB. That cost is unavoidable at join (fresh
world), but today it is also paid on **every** transition, per peer, for zero applied entries.

## 1. Current behavior

`xrr_send_world_seed` rides inside `send_load_level` (`xrr_net_send_level.cpp:147`), gated only on
`kind != XRR_LOAD_SAVE_LOAD_DETACH`. Five call sites, split by one question — does the peer build a
fresh world afterwards?

| Call site | Peer's world afterwards | Seed |
|---|---|---|
| join handshake, `xrr_rpc_join.cpp:701` | fresh `new_game` build | needed |
| returning-peer reconnect, `xrr_net_script.cpp:624` | fresh build (peer booted a fresh actor) | needed |
| save-load DETACH, `xrr_net_level_change.cpp:573` | none (world being discarded) | already skipped |
| save-load deferred bundle, `xrr_net_level_change.cpp:731` | fresh build from the loaded save | needed |
| transition broadcast, `xrr_net_level_change.cpp:394` | **cross-level: local `ChangeLevel` — autosave+reload, entire peer alife persists.** same-level: disconnect + fresh rebuild | cross-level: **dead weight**. same-level: needed |

Only the transition site changes. Everything else stays exactly as is.

## 2. Why the cross-level re-send is provably redundant

- **Every peer-side seed entry but a non-saved zone is saveable by construction.** The selection
  predicate (`xrr_is_static_world_seed_se`) requires `flCanSave` of every class except anomaly
  zones, and entries round-trip verbatim through Spawn_Write, so the peer's copies carry the flag
  too — they ride the transition autosave like any all.spawn object. (This is the exact inverse of
  why mirrors/proxies must be `flCanSave=FALSE`.) A zone a mod spawned non-saved is dropped by the
  transition save on both machines; the skip stays correct because the mod re-spawns it and the
  host announces it again through the runtime delta — `s_host_seeded` never records a non-saved
  fixture, so the delta is not suppressed.
- **Run evidence** (ownership-split run, 2026-08-09, recorded in the runtime-seed plan): after a
  host-driven level round trip the peer logged `seed applied 0/1157 present=1157` — all entries
  survived the autosave; the re-sent seed applied nothing.
- **Mid-session changes have their own voices**, all on the reliable stream, which stays connected
  through a cross-level transition and buffers during the load screen: creation via the runtime
  delta (with the D4 retry queue for arrival-before-spawn), release via `STATIC_RELEASED`
  (purges pending retries/mutations for its ids), state via the se_object mutation batches.
  A delta dispatched mid-teardown (no world yet) falls back to the stash
  (`xrr_world_seed.cpp:517-529`) and applies at the world-create seam — independent of the join
  burst, unaffected by this change.
- **The decision is symmetric and host-computable.** The host already derives `same_level` at
  `xrr_net_level_change.cpp:338` and already branches the inventory bundle on it *for the same
  autosave-persistence reason*; the peer independently derives the identical
  `fresh_rejoin = same_level || is_save_load` at `xrr_rpc_join.cpp:394`. The group-transition model
  keeps every peer on the host's level, so the two computations cannot disagree.
- **The peer needs no changes.** The stash is consumed on apply (swap-and-clear,
  `xrr_world_seed.cpp:627-630`); an empty stash at a seam is a logged no-op
  (`apply seam: stash empty`). `s_host_seeded` persists across transitions by design
  (`xrr_world_seed_clear` is session-end only), so the delta voice stays quiet for known ids.

## 3. Rejected: location-scoped serving

Serving only the target level's entries breaks the seed's contract — peer registry == host
registry, **all levels**, by construction:

- The peer-side ownership predicate (`xrr_is_static_world_seed_se` on the peer's own SE),
  `STATIC_LIVE_SET`'s all-levels spawn-id bitset, probe-first id adoption, and PDA treasure spots
  for other-level mod stashes all consume the full set.
- The mutation voice makes partial seeding actively unsound: pending mutations are id-keyed with a
  purge deadline that assumes the fixture eventually exists. A mutation for an unseeded level
  parks, times out, dies — the fixture later arrives on transition *without its state*. Drift with
  no repair channel.
- It doesn't remove the recurring cost — it converts one full send at join into a top-up burst on
  every cross-level transition, plus new machinery (per-peer seeded-level tracking, delta
  filtering). This plan's skip removes the recurring cost entirely, with none of that.

## 4. Implementation

No wire change, no proto bump: `JOIN_WORLD_SEED` is a separate message on the same stream and its
absence is already a legal peer state; the LOAD_LEVEL payload is untouched.

**`send_load_level` grows an explicit `bool with_seed` parameter** (no default — every caller
states intent):

1. `xrr_net_manager.h:418` — signature.
2. `xrr_net_send_level.cpp` — the seed block's condition becomes `if (with_seed)` (the kind check
   there is subsumed; the lease keeps its own DETACH check, different rationale). Append the flag
   to the `Sent LOAD_LEVEL` log line (`seed=%d`) — with the skip in place, `kind=transition` alone
   no longer implies a seed burst, and triage needs the send side to say so.
3. Call sites:
   - `xrr_rpc_join.cpp:701` (join) → `true`
   - `xrr_net_script.cpp:624` (reconnect) → `true`
   - `xrr_net_level_change.cpp:394` (transition) → `same_level`
   - `xrr_net_level_change.cpp:573` (save-load DETACH) → `false`
   - `xrr_net_level_change.cpp:731` (save-load deferred bundle) → `true`

Peer side: zero changes. `apply seam: stash empty` becomes the *expected* peer log signature after
a cross-level transition; it stays loud because it still distinguishes "nothing arrived" from
"applied N" — the send-side `seed=0` is what tells the reader it was deliberate.

## 5. Interaction with the dyn-anomaly migration

Ordering-independent — both edits touch different files and the skip applies to whatever the seed
contains. One contract for that plan (and any future seed cargo): **the transition re-seed no
longer exists as an accidental repair mechanism.** A fixture the peer loses to a silent failure
stays lost until the next fresh build (rejoin/save-load). Reliable-send failures are loud post-R3
and treated as bugs; do not design against the re-seed.

## 6. Accepted risks

- Repair-by-reseed gone (§5). Next fresh build still repairs.
- The persistence mechanism is now solely the engine's own cross-level autosave — which is exactly
  the vanilla mechanism, and the same one the inventory-bundle skip on this arm has trusted all
  along. An autosave that fails to persist alife is an engine-level failure bigger than the seed.

## 7. Test gates (2-machine)

1. **Cross-level skip.** Host places a seed-class fixture (e.g. HF furniture) mid-session (peer
   receives it via delta), then takes a level changer, then returns. Pass: fixture present on the
   peer on both levels; host log shows `seed=0` on the transition LOAD_LEVELs and no
   `[worldseed]` burst between them; peer logs `apply seam: stash empty` at the transition seams.
2. **Fresh builds still seed.** Host loads a save with the peer connected. Pass: peer's deferred
   LOAD_LEVEL applies a full seed (`seed applied N/N`, host `seed=1`).
3. **Rejoin still seeds.** Peer quits to menu and rejoins mid-session. Pass: full seed applies.
4. *(timing-gated, optional)* Fixture placed while the peer sits in the transition load screen.
   Pass: peer logs `delta stashed — no world yet` then creates it at the world-create seam.

## 8. Run record — 2026-08-10, GAMMA 2-machine

Gates 1–3 PASS, gate 4 unrun (optional, timing-gated).

- **Gate 1:** both transition LOAD_LEVELs logged `seed=0`, no `[worldseed]` burst between them,
  peer logged `apply seam: stash empty` at the seams; a repositioned med-case fixture persisted
  across the round trip on both machines.
- **Gate 2:** save-load bundle sent `seed=1`; peer applied 2966/2972 with the standing 6 furniture
  retry entries — identical to the first join.
- **Gate 3:** mid-session rejoin applied the same full seed.

Side discovery, unrelated to this change: after the save load the repositioned box vanished on the
peer only. The peer seeded and spawned it correctly; the host's session-scoped `s_released_statics`
join replay then deleted it — the release was recorded in the *discarded* timeline (the loaded save
predates the pickup), and the list was cleared only at session end. Fixed in the follow-up commit:
`on_host_save_load` now clears the tombstones (same rationale slot as `XrrPdaSync::on_world_reload`).
