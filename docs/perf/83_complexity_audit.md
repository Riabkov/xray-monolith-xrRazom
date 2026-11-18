# 83 — Algorithmic-complexity audit (code-only sweep, 2026-08-18)

Three parallel doc-blind sweeps over the full xrRazom tree (`sync/`,
`net/`+`core/`, `ai/`+`mirror/`+`player/`), hunting cost that *scales* —
the class W6/W7 belonged to. Everything below is tree-verified with
file:line; no claim originates from a plan doc. Tiers are by when the cost
bites, not by elegance.

---

## Tier 1 — bites at CURRENT scale (2 players, GAMMA), never exercised by our captures

1. **`xrr_send_relation_sync` walks all of `Level().Objects` per connected
   peer bullet** — `sync/xrr_relation_sync.cpp:331`, called unconditionally
   from `xrr_handle_peer_npc_hit` (`net/xrr_rpc_npc_hit.cpp:173`).
   O(objects) smart_cast sweep + a reliable packet **per bullet that hits an
   NPC**. A peer on full-auto in a firefight = tens of full sweeps/second.
   The `pers_count < 128` guard does not bound the walk (it counts nonzero
   goodwill only). **Our W2 capture fired at a wall — no NPC hits — so this
   never showed.** The worst finding in the tree.
2. **`host_discovery_sweep` join freeze** — `sync/xrr_pda_stash.cpp:350`:
   entire a-life registry (no online filter) × 6 spot types ×
   `HasMapLocation` (itself a linear scan over all map locations), plus a
   `shared_str` per probe, all in ONE frame at first peer join; each hit
   additionally triggers the 8192-entry news-i18n copy+sort (finding 6).
   Multi-second host freeze on a mature save — likely a known-but-
   unattributed join hitch.
3. **`dispatch_pending` backlog bookkeeping is O(D²)** —
   `net/xrr_net_rpc.cpp:1011-1201`: ~8 full traversals + 2 moves of the
   whole deferred backlog per frame while only 4 ms of real dispatch runs;
   `m_deferred` is unbounded. A transient flood grows the very cost that
   prevents draining it — the exact spiral `DISPATCH_BUDGET_MS` exists to
   prevent.
4. **W8 latch escape hatch (regression in `499f8c205`-era work)** —
   `net/xrr_net_rpc.cpp:959-1005`: a world-gated `STATIC_LIVE_SET` re-arms
   `m_join_flow_pending` every frame for the whole peer world-build window,
   so `dispatch_pending_join` swap-and-resplices the entire (peaking) queue
   per frame exactly when it's least affordable — the early-out defeats
   itself. Fix shape: separate world-gated flag consulted with a cheap
   `ai().get_alife()` check before swapping.
5. **`broadcast_reliable` copies the payload once per peer** —
   `net/xrr_net_rpc.cpp:446-454`: per-connection `make_packet` alloc+copy;
   `broadcast_unreliable` already builds one packet outside the loop. Lands
   hardest on the big reliable join payloads. Mechanical fix.
6. **`disg_eval_proxy` full object walk per disguised peer at 4 Hz** —
   `sync/xrr_relation_sync.cpp:1336`, no distance cull, no early-out
   equivalent to `disg_unpin_allies`'s gate. Active whenever any peer wears
   a disguise (a normal GAMMA activity).
7. **`m_sent`/`m_peer_sent` leak on the Phase A.5 prune path** —
   `ai/xrr_ai_broadcast.cpp:1065-1066` erases only `m_alive_npcs`; the
   per-entity baseline (with an `xr_string`) and the whole per-peer map
   survive until level transition. One-line fix (erase all three).
8. **`mark_explosion_area` full object rescan per explosion** —
   `sync/xrr_physics_sync.cpp:535` — the one physics scan that never got
   the cursor treatment; a grenade volley stacks several full walks into
   one frame.

## Tier 2 — bites at scale (3+ peers, 50+ NPCs, warfare), structural

9. **The broadcast amortization cap starves the LOD design** —
   `ai/xrr_ai_broadcast.h:25` + `.cpp:1085-1151`: actual per-NPC rate is
   `tick_rate × 20 / eligible`; at 100 eligible NPCs a NEAR-band NPC gets
   12 Hz instead of 60, the positional cursor makes rotation unfair, and no
   priority ordering exists. Failure mode is "peers look choppy", invisible
   in host frame stats. Compounding design flaw: `target_period_ms` keys
   its load metric off ALL registered NPCs, not eligible ones
   (`:930-936` vs `:1040`) — a big map double-penalizes exactly the NPCs
   peers watch. Fixing the metric is prerequisite to fixing the cap.
10. **Phase A.5 eligibility is an uncapped O(NPCs × peers) floor per 16 ms
    tick** (`ai/xrr_ai_broadcast.cpp:1023-1063`) and **the crow rebuild runs
    the same geometry per FRAME** (`mirror/xrr_mirror_registry.cpp:661-729`)
    — ~2× more often than the 60 Hz consumer, for a set that changes only on
    peer view/NPC movement. Dirty-flag or coarse spatial hash territory.
11. **Per-NPC reliable edges are un-batched** — planner/control/weapon edges
    each pay the per-peer packet copy (finding 5) per NPC per state change;
    up to ~1200 reliable sends/s in a big firefight. NPC_SHOTS already
    batches per tick — the pattern exists.
12. **`warfare_visible` is O(squads²) every 500 ms on the peer**
    (`sync/xrr_squad_sync.cpp:690`) — fine at 50 squads, catastrophic at
    1000 (warfare).
13. **News i18n decompile copies+sorts the 8192-entry name map per news
    line** (`sync/xrr_news_i18n.cpp:443`) — continuous under warfare.
14. **Host ingest capped at 64 msgs/frame while relay is O(P²)**
    (`net/xrr_net_manager.cpp:580-605`) — the first hard ceiling as peer
    count rises. **33+ peers is release-build UB** (u32 masks,
    `ai/xrr_ai_broadcast.cpp:1014`) — clamp costs nothing.
15. **Join-path id-space scans** — `host_lease_owner_of` O(peers × 2048)
    per promotion with no reverse index; `host_mint_possession_id` re-walks
    the block table per minted item (`core/xrr_id_space.cpp:435-521`).
    ~3M+ comparisons per joining peer; invisible in steady state.

## Tier 3 — hygiene: allocation churn, linear scans, unbounded growth

- Per-tick function-local scaffolds that should be capacity-retaining
  members: AI broadcast tx/eligible (`ai/xrr_ai_broadcast.cpp:974-1018`,
  ~400-900 allocs/s), physics/corpse tick vectors
  (`sync/xrr_physics_sync.cpp:690`, `xrr_corpse_sync.cpp:148`), per-fanout
  `conns` vectors (`net/xrr_net_manager_send.cpp:99-131`).
- Per-message string churn: `XrrPeerDb::find` 2 allocs per lookup on the
  PLAYER_STATE path (`player/xrr_peer_db.cpp:15-33`); pstor 5 s full rescan
  (`sync/xrr_peer_pstor.cpp:352`); party-HUD O(P²) accessors with
  `std::advance` over an unordered_set (`net/xrr_net_script.cpp:247`).
- Hot-path helpers: `xrr_is_mirror_npc` hashed ~10-12×/mirror/frame from
  engine UpdateCL sites (cache a bool on the object);
  `xrr_find_nearest_proxy` re-resolves instead of using the per-frame view
  cache (`mirror/xrr_mirror_registry.cpp:514`); nameplates run
  `CalculateBones` before the off-screen cull (`ui/xrr_nameplates.cpp:140`);
  kinematic interp runs 4 dynamic_casts before its epsilon gate
  (`sync/xrr_physics_sync.cpp:398`).
- Burst-quadratic queue dedups: corpse-broadcast/npc-snapshot/parts-resync
  pending scans (O(k²) on a squad wipe), `XrrNpcInventoryQueue` mid-vector
  erase + linear `has_pending`.
- Unbounded session growth: `s_destroyed_ids` (grows the JOIN payload
  monotonically — the one that matters), talkable maps, `m_culled`,
  `s_synced_containers` (TTL only on lookup), `s_se_last_crc`, `XrrPeerDb`
  (nickname-keyed, remote-extensible), HELLO manifest accepts 65535
  wire-controlled string allocs pre-auth (`net/xrr_net_handshake.cpp:156`).
- Diagnostics perturbing measurement: `s_rpc_out_stats.maybe_log()` per
  send per peer (`net/xrr_net_rpc.cpp:429`) — belongs at frame boundary.

## Verified clean

`xrr_buf` growth policy, lua_call helpers, perf-stats struct, handler
dispatch O(1), single inbound copy per message, sched peer-view refresh,
tombstone pruning, the join/world-entry one-shot registry walks (intended),
and every early-out-on-empty queue drain in `sync/`.

---

**Method note:** all three sweeps were instructed to ignore `docs/` entirely
— every claim above was read from the tree. This audit exists because two
stale-doc incidents and one wrong-recommendation incident (ladder 81) showed
doc-derived claims can't be trusted un-grepped.

---

## Verification addendum (2026-08-18, claim-by-claim re-audit before fixing)

Every claim above was independently re-verified against the tree before any
fix landed. Confirmed as written: 1, 2, 3, 5, 6, 7, 8, 9, 11, 12, 13, 15,
T3-a/b/c. Corrections to the record:

- **Item 2:** the copied+sorted 8192-entry structure is the *name journal*
  (`s_name_map`, `NAME_MAP_MAX=8192`); the template ring journal touched by
  the same `decompile()` is 512 entries. Cost as claimed, attribution refined.
- **Item 3:** "~8 full traversals" holds only with `g_xrr_rpc_stats` /
  `g_xrr_perf_probe` enabled; the default release path was 6 traversals +
  2 moves. The O(D)-bookkeeping-per-frame spiral was real either way.
- **Item 7:** worse than claimed — not just a leak. A stale `m_sent` /
  `m_peer_sent` baseline surviving id reuse produced wrong first deltas and
  suppressed/spurious weapon-change edges.
- **Item 10: partly DEBUNKED.** The crow rebuild's per-frame cadence is
  deliberate design, not overrun: its consumer (`AlwaysTheCrow` via
  `xrr_peer_wants_crow_id`) runs per engine frame too, and
  `xrr_mirror_registry.cpp` (crow-set comment block) documents the inversion
  that made each consumer call O(1) at the price of one per-frame rebuild.
  There is no 60 Hz consumer to be "2× faster than". The Phase A.5
  O(NPCs × peers) eligibility floor is real, but a dirty-check can't help
  (detecting a position change costs the same distance math) and throttling
  the crow cadence changes host-side simulation fidelity — no behaviour-safe
  fix exists inside this item; left as-is.
- **Item 14: DEBUNKED in practice.** The handshake already hard-rejects
  joins at `max_players` (`xrr_net_handshake.cpp`, `ui_xrr_session_full`),
  and `xrr_max_players` is console-clamped to [1,4]
  (`console_commands.cpp`) — the 33-peer u32-mask UB is unreachable. A
  one-line release clamp was still added next to the `VERIFY` in
  `xrr_ai_broadcast.cpp` as insurance against a future cap raise. The
  64/frame host ingest cap and O(P²) relay are inherent star-topology
  properties, not defects.
- **Item 15:** the dominant cost is `host_lease_owner_of` (O(peers × 2048)
  per promoted item, all session long, not join-only); the
  `host_mint_possession_id` block walk is O(≤256) (block table), not ~2048 —
  that constant belongs to `LEASE_INITIAL`.
- **T3-e:** "4 dynamic_casts" overstated — 1 `smart_cast` + 3 virtual
  accessor calls before the epsilon gate. The hoist was still safe and done.
- **T3-d** (`xrr_is_mirror_npc` per-frame hashing from engine UpdateCL
  sites): mechanism plausible but the per-mirror-per-frame count was not run
  to ground; needs its own engine-side pass before caching a bool on the
  object. Not fixed in this round.

---

## Tier-3 verification round (2026-08-18, the items the fix round left)

Every remaining Tier-3 claim re-verified against the tree; fixed only where a
behaviour-neutral fix carries its weight. **Fixed:**

- **Per-tick scaffolds → capacity-retaining file-scope statics**, cleared in
  the owning `reset()`: AI broadcast `tx`/`eligible`/`to_prune` — the PeerTx
  slots are reused so each peer's `XrrWriter` buffer stays warm across ticks
  (that buffer's regrowth was the dominant share of the ~400-900 allocs/s; a
  departing peer's slot is dropped by resize); physics `eligible`/`to_erase`/
  `players` + the emit writer (60 Hz); corpse `players`/`to_erase`/`states` +
  the emit writer (30 Hz). The per-fanout `conns` vectors
  (`xrr_net_manager_send.cpp`) were NOT in this round's scope. Closed since: that file is
  gone, and every fan-out takes its list from `XrrNetManager::ready_conns`, a function-static
  vector cleared per call (`xrr_net_manager.cpp`).
- **HELLO manifest pre-auth alloc** (`xrr_read_config_manifest`):
  `out.reserve(count)` honoured a wire-controlled count up to 65535 — a
  multi-MB reserve purchasable with an 8-byte pre-auth payload. Now bounded by
  `rd.remaining() / 6` (minimum encodable entry: u16 len + u32 crc). Legit
  manifests reserve exactly as before, since every real entry is > 6 B.

**Verified real but left as-is** (magnitude bounded far below measurable; a
fix would add code for nothing):

- **pstor 5 s full rescan** (`xrr_peer_pstor.cpp` `report`): the walk IS the
  mechanism — actor pstor has no universal write hook, and amortizing
  `lua_next` across frames is unsound under table mutation. Cost capped by
  `XRR_PEER_PSTOR_COUNT_MAX`=256 / `TOTAL_MAX`=64 KB at 0.2 Hz.
- **Party-HUD O(P²) accessors** (`lua_players_peer_host_id_at`): ≤16 iterator
  steps per enumeration at the console-clamped P≤4, consumed by a 500 ms HUD
  refresh (`REFRESH_MS`, `xrr_peer_hud.script`); other Lua callers are
  event-driven.
- **Burst-quadratic queue dedups**: corpse-broadcast / npc-snapshot schedule
  dup-scans are O(k) per call with k = in-flight deferrals (a squad wipe is
  tens → hundreds of u16 compares in total); the parts-resync enqueue
  coalesce scan is the same shape and its tick already compacts in O(n) with
  the re-entrancy-safe copy pattern; `XrrNpcInventoryQueue`'s mid-vector
  erase moves cheap movable entries at ≤2 applies/frame.
- **T3-d, the deferred engine-side pass — now run.** 22 per-frame call sites
  (plus ~30 event/sched sites). Per mirror stalker ~13 calls/frame (+1 with a
  locked aim target, +1 while the weapon renders): 4 in
  `CAI_Stalker::UpdateCL`, 3 in `CCustomMonster::UpdateCL` (two more
  short-circuit on the normal interp path), 6 in the stalker animation
  manager (`standing()` ×3 — `stalker_animation_manager.cpp:148` — plus
  `strapped`, `mirror_planner_state`, `play_legs`), 1 in `weapon_bones`
  (render-gated). Mirror monster: 6/frame (poltergeist 7). Each call is a
  singleton read + `unordered_set<u16>::count` → ~750 hash lookups/frame at
  50 mirror stalkers ≈ 10-25 µs. **Not caching a bool on the object**: the
  flag would have to flip on register/unregister AND the live→corpse
  transition (`move_to_dead` keeps the id, flips `is_mirror`), and survive
  the teardown window where ids stay registered until the objects die — a
  real desync risk priced against tens of µs. Revisit only on profiler
  evidence.

**Growth claims — the record corrects mostly to "already guarded":**

- **`s_destroyed_ids`: stale as headlined.** Cleared per level change
  (`clear_level_sync_state`) and session end, pruned on id re-mint
  (`xrr_destroyed_prune`, `xrr_alife_send.cpp`). Growth is destroyables
  destroyed in the current level visit at 2 B each; the JOIN payload does not
  grow monotonically across a session.
- **Talkable maps**: host side pruned by `xrr_npc_talkable_forget` on
  release/offline; peer side bounded by design (a recycled id is overwritten
  before its mirror exists — comment at the store); both are level state
  (`XrrPerLevel` in `sync/xrr_npc_lock.cpp`).
- **`m_culled`**: erased on corpse register (id-recycle guard) and on scan
  re-add, cleared on reset — bounded by per-level corpse population.
- **`s_synced_containers`**: TTL erase happens only on lookup, but the map is
  cleared per level and holds 12 B per touched container — residual is noise.
- **`s_se_last_crc`**: pruned in `xrr_world_seed_forget` (id-recycle
  rationale already in place), cleared per session.
- **`XrrPeerDb` remote-extensible**: `ensure()` is reachable only from the
  HELLO accept and join paths, i.e. per fingerprint-matched peer nickname;
  the sidecar load caps at 256. Accepted under the co-op trust model — a hard
  live cap would turn a legitimate new-nickname rejoin into data loss.

## Left open after both rounds

- **Item 9's priority ordering is deliberately not implemented.** Serving NEAR-band NPCs first
  inside the amortization cap would starve FAR mirrors outright. A fix needs a design decision
  first, for example a capped NEAR share of each tick's budget.
