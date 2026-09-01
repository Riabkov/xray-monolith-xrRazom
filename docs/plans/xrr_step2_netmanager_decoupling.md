# Step 2 (widened) — `XrrNetManager` decoupling

**Status:** Design. Grounded 2026-09-01 against `architecture-cleanup` @ f2aec5090 by a
three-wave agent pass (9 extraction + 3 analysis + 2 adversarial review), per
`xrr_step2_decoupling_grounding_task.md`. The adversarial wave killed one third of the
first draft's build list (§4.4) — that rejection is part of this design, not a footnote.
**Parent:** ADR-001 (`docs/plans/xrr_architecture_direction.md`), Action Items → Step 2.
**Widens:** `docs/plans/xrr_step2_netmanager_shrink.md` — the narrow six-move design. Its
five commits land here **verbatim** as commits C2–C6; its §5 tables remain the doc of
record for them and are not restated. Everything it verified was re-verified at
f2aec5090 (`h:1043/1081/1087/1125`, `cpp:1239/1240/1689`, `:1785-1798`, `:1863` — all hold).

The question this doc answers, with evidence: **what responsibilities does
`XrrNetManager` actually hold, and which of them can leave?** The answer is not a
header-size number. It is: one deletion, one rule, six state moves (five from the
narrow doc), one new module — and a named list of what stays, including a large
relocation that looked attractive and failed adversarial review.

---

## 1. Premises, re-derived (2026-09-01)

Extraction method: six census agents produced per-method direct **and transitive**
member-touch sets for every out-of-line `XrrNetManager::` definition; one agent read
the full header for the member census; one enumerated every external call site; one
audited the Lua and engine-bridge surfaces; one ran `XrrSendChannel` git forensics.
Overlapping extractions (routing-primitive member sets, definition indices) were
produced independently by three agents each and agreed exactly. Two adversarial
reviewers then attacked every enumeration below against the tree; their corrections
are already folded in. The full extraction is committed beside this doc as
`xrr_step2_decoupling_datapack.md`.

| # | Claim (task fact base, 2026-09-01) | Now | Verdict |
| --- | --- | --- | --- |
| 1 | 197 method definitions across 8 TUs (send 112, mgr 52, …) | **198**: send.cpp 112 confirmed; `xrr_net_manager.cpp` **53** — the static GNS trampoline `s_on_connection_changed` (`:1916`) is an out-of-line member definition the original count missed; small TUs 11+9+6+4+2+1 confirmed | **drift (+1)** |
| 2 | ~85 data members, regex-approximate | **89** by full-header reading: 4 public + 85 private, incl. `m_L`, the `STEAM_CALLBACK_MANUAL`-generated `m_cb_join_requested`, and `static s_instance`. The narrow doc's 86 is short by exactly those three. Every prior count differed by its regex's blind spots; 89 is by enumeration and is final | **superseded** |
| 3 | Chokepoint: `send_to_host_reliable` 36 call sites, `send_rpc_all` 25, `send_rpc_to` 13, `send_up_or_fanout` 9, `send_rpc_to_conn` 6 | Complete grep, internal+external: **60 / 64 / 31 / 18 / 12**, plus `get_my_snetid` 57, `send_rpc_all_unreliable` 9, `route_any_to_any` 9 (all internal), `send_rpc_all_except` 8, `relay_raw_reliable_except` 6, `send_rpc_all_incl_joining` 5, `relay_player_state_to_all_except` 2, `send_rpc_to_conn_unreliable` 1 | **refuted — undercounted ~2×**; the chokepoint is bigger than claimed |
| 4 | Lua: 158 `.def(` — 17 member-pointer + 141 free adapters | **Verified as stated** (a first-draft "correction" to 170 was itself wrong and was caught in review). The 158 `.def(` are class-member binds: 17 `&XrrNetManager::` + 141 `&lua_*`. Additionally **12 module-level `def(`** binds exist that the fact base did not count: 7 `lua_*` (5 facade accessors + 2 gated wrappers) + 5 direct free-function binds — 170 bind expressions in total | **verified + extended** |
| 5 | `XrrSendChannel`: one implementation, one consumer | Confirmed — and the consumer calls **2 of its 4** virtuals, never per-tick. Origin: **5e2ba3628** (2026-05-14), *"decompose XrrNetManager god object into 6 focused classes"* — the commit message records a 498-line header shrunk to **433; it is 1,244 now** | **verified + history recovered** |
| 6 | 402 `XrrNetManager::get()` sites | **401**, 60 files, all inside `xrRazom/`. Top three match exactly (mirror_registry 27, relation_sync 24, world_items 21). Separate population: `instance()` via the `M()` helper feeds ~105 calls in `xrr_net_script.cpp` | **noise (−1)** |
| 7 | — | **Zero engine files outside `xrRazom/` reach the class in code** (two comment mentions). The `xrr_engine_bridge.h` discipline holds with no exceptions | **new** |
| 8 | — | `is_host` (285 external call instances) + `is_session_active` (123) = **41%** of all external method calls on the class. Its biggest external job is answering "who am I" | **new** |
| 9 | — | **85 distinct functions/struct-fields take `XrrNetManager*`/`&` as a parameter or field** and never call `get()` themselves — a first-class idiom (whole files: `xrr_peer_pstor`, `xrr_player_sync`, `xrr_wounded`, `xrr_telekinesis_sync`) | **new** |
| 10 | — | The ~190-fn engine-bridge surface reaches the manager **only via public methods**, with exactly one direct member touch in ~190 bodies: `xrr_on_item_condition_set` → `m_item_condition_sent` (already the narrow doc's §2.6 target) | **new** |
| 11 | Narrow doc corrections (line drift, §2.1 include, §2.6 bools dropped, §2.5 justification) | Absorbed as stated; nothing below restates the old values. §2.6's two bools stay dropped; §2.5 stands on the contract argument alone | **absorbed** |
| 12 | — | **Regrowth**, measured two ways because the countings disagree at the edges: (a) sender-shaped declarations by regex (`rpc_|send_|relay_|broadcast_` over out-of-line defs): 64 → 121, **+57 net over 3.60 months**; (b) full method-census diff: +119 definitions added of which 77 are domain senders, −30 senders removed by re-filing into modules, **+47 net**. Both countings give **+13 to +16 net senders/month**; this doc argues from the conservative low end. Either way, 65% of everything added since the last decomposition is stateless senders | **new — the load-bearing number in this doc** |

Corrections found in *this* doc's own inputs, so nobody launders them: the Wave 1 count
of `end_session`'s direct members was 49; a full re-read gives **50** (the miss is `m_L`,
the same identifier every prior regex census also missed). Wave 1's Lua-bind count of
170 conflated two populations (premise 4). Wave 2's first regrowth estimate was
~7/month; the measured range is 13–16.

---

## 2. What the class actually holds

198 definitions cluster into twelve groups when driven by transitive state-touch sets
(the full per-method tables are committed as `xrr_step2_decoupling_datapack.md`; every
row below is traceable to it — the partition itself is its §K). Defs column sums to
198. Clusters are labeled **K1–K12** so they cannot be confused with commit ids C0–C7.

| Cluster | Defs | Exclusive state | Verdict |
| --- | --- | --- | --- |
| K1 routing primitives (14 public `send_*`/`relay_*`/`get_my_snetid` + the private `ready_conns` helper) | 15 | none | **stays** — it *is* the public contract (§3.5) |
| K2 outbound domain senders | **96** | **none** | filing rule (§3.2); relocation rejected in review (§4.4) |
| K3 peer-report (progress/stats/condition/peer-var) | 8 | 14 members | moves — narrow doc §2.3/§2.4 (commits C4–C5) |
| K4 transport + GNS-thread handoff + session establishment | 21 | 18 members | **stays** — physical thread boundary (§3.5) |
| K5 join/boot/level-change latch pool | 23 | 26 members | **stays** — cannot split (§4.2) |
| K6 peer-proxy/dummy registry | 13 | 3 members | one field moves (narrow §2.2, commit C3); rest stays |
| K7 sub-object touchers (weapon-change, grenades, mutant loot) | 5 | none | stays; see §4.4 |
| K8 send-TU domain scratch | 12 | 5 members | teleport trio → new module (§3.4, commit C7); item-condition → narrow §2.6 (commit C3) |
| K9 connection health | 1 | 1 member | moves — narrow doc §2.5 (commit C6) |
| K10 `m_player_sync` | 0 | 1 member | moves — narrow doc §2.1 (commit C2) |
| K11 lifecycle root (`update`/`tick`/`end_session`) | 3 | — | **stays** — a cross-cut, not a responsibility (§4.1) |
| K12 Lua registration | 1 | none | untouched |

Two structural facts drive every decision below:

**Fact 1 — the entanglement is real for class extraction and absent for free-function
relocation.** 116 of 198 definitions transitively reach the routing union
`{m_players, m_rpc, m_client, m_is_host, m_is_lan, m_lan_id}`. Any sender *class*
would need transport-owned state — blocked. But 28 non-manager `.cpp` files already
send through `XrrNetManager::get()->send_rpc_*()` today, owning nothing. The exit for
K2 is the shape the codebase already uses, not a new abstraction. (§4.4 records why
even that exit is rule-first, not relocation-first.)

**Fact 2 — the 2026-05 decomposition held; the regrowth went where state extraction
can't reach.** Diffing the class 5e2ba3628 → f2aec5090: every extracted cluster
(`XrrPendingJoin`, `XrrPendingRestore`, `XrrPlayerDummyRegistry`,
`XrrNpcInventoryQueue`) held and grew *in place*; `XrrStaleEntityCleanup` was
root-caused away (`e7011109b`). Not one regrew into the manager. The header's +811
lines are dominated by stateless domain senders (premise 12), plus ~18 join/level
latches. Meanwhile the same interval *removed* 30 senders by re-filing them as domain
free functions (`xrr_request_container_contents`, the eight `send_map_spot_*` →
`MAP_SPOT_DELTA` in `pda_sync`, trade/npc-lock/id-space senders). The codebase knows
the mechanism; what it lacks is the rule that makes it the default. A state-driven
split alone will hold — and will not slow the regrowth, because the regrowth is
stateless.

---

## 3. Design

Eight commits: C0 (rule) + C1 (deletion) + C2–C6 (the narrow doc, verbatim) + C7
(teleport module). Behavior-neutral throughout: no wire change, no
`XRR_PROTOCOL_VERSION` bump, no Lua-visible change, no fixes riding along.

### 3.1 Delete `XrrSendChannel` (commit C1)

The interface was created by 5e2ba3628 to decouple `OnlineBulkAccumulator`. The
grounding found:

- One implementer, one consumer; the consumer calls `get_my_snetid` (`:39`, `:91`) and
  `send_rpc_to` (`:87`, `:102`) — **2 of 4 virtuals, never on a per-tick path** (join
  Phase A one-shots and teardown edges only).
- **Zero uptake in 3.6 months.** Every send-capable sub-object added since
  (`XrrAiBroadcast`, `XrrPhysBroadcast`, `XrrCorpseBroadcast`) chose
  `class XrrNetManager*` — the same commit even used parameter injection for
  `MirrorRegistry` on the adjacent line. The concrete pointer is the pattern (85
  route-c functions); the interface is the outlier.
- **Only 16 of send.cpp's 112 senders could relocate through today's four virtuals**
  (row list: data pack §G). Everything else needs `send_to_host_reliable`/`send_up_or_fanout`/
  `route_any_to_any`/`is_host` — none on the interface, and five primitives call
  `SteamNetworkingSockets()` directly, bypassing `m_rpc`. Growing the interface to
  cover them yields ~14 primitives + `is_host` + `is_session_active` + identity +
  dummy lookups: the `INetManager` this task's anti-pattern list and ADR-001's Option B
  rejection both name. Deleting closes that door.
- **No include cycle returns.** Pre-commit `xrr_online_bulk.h` forward-declared
  `XrrNetManager` (verified via `git show 5e2ba3628^`). Tree invariant: **71 files
  include `xrr_net_manager.h`; all 71 are `.cpp`.** The revert makes it 72, still zero
  headers.

**Complete edit list (4 code files + 3 docs):**

| Location | Edit |
| --- | --- |
| `net/xrr_send_channel.h` | delete the file (13 lines) |
| `net/xrr_net_manager.h:8` | drop `#include "xrr_send_channel.h"` (**`:8`, not `:7` — `:7` is `xrr_net_rpc.h`, which stays**) |
| `net/xrr_net_manager.h:36` | drop `: public XrrSendChannel` |
| `net/xrr_net_manager.h:55, :490, :825, :826` | drop `override` on `get_my_snetid`, `send_rpc_all_unreliable`, `send_rpc_all`, `send_rpc_to` |
| `sync/xrr_online_bulk.h:4, :24, :47` | `class XrrSendChannel;` → `class XrrNetManager;`; ctor param and member become `XrrNetManager&` — byte-identical to the pre-5e2ba3628 shape |
| `sync/xrr_online_bulk.cpp:4` | include swap → `../net/xrr_net_manager.h` |
| `sync/xrr_online_bulk.cpp:39, :87, :91, :102` | the four calls through `m_channel` — rename-only |
| docs | this doc and the grounding task mention it historically (no edit needed beyond status); **`docs/plans/xrr_gns_lane_separation.md:86` needs a real edit** — it nominates `XrrSendChannel` as "the natural place to add a lane parameter" and calls it "the interface all sends already funnel through", which §3.1's 16-of-112 count refutes; C1 invalidates that doc's step and must say so there |

`m_online_bulk{ *this }` (`h:1072`) is unchanged — after the revert it binds
`XrrNetManager&` identically, and a reference member to the enclosing class needs no
completeness gymnastics.

This commit is a **devirtualization**, not a pure text move: with one implementer, all
four dispatch sites already resolved to the same bodies; the call kind changes, the
target does not. It removes the class's only virtuals (verified: the only other
`virtual` tokens in the header are `virtual_port` parameter names) and its vtable
pointer. The performance effect is single-digit indirect calls per frame — stated, not
sold. Admitted cost: `xrr_online_bulk.cpp` becomes the 72nd TU compiling the manager
header (which pulls the Steam SDK) — the one thing the interface actually bought.

Where code in this programme passes the manager around, it takes **`XrrNetManager*` as
an explicit first parameter** — the existing route-c idiom, not a decoupling win in
itself. It makes the dependency explicit; it does not shrink it. If a later step wants
senders that provably cannot reach session state, the mechanism to argue *then* is a
flat free-function transmit header in the `xrr_engine_bridge.h` style — argued on its
own merits, not smuggled in as the channel's replacement.

### 3.2 The filing rule (commit C0)

The only measured structural regression is K2's growth: **+13 to +16 net
senders/month** (premise 12). No relocation fixes a rate; only a rule does.
`CLAUDE.md` *Message protocol → Adding a message*, step 2, currently points the writer
at `xrr_net_manager_send.cpp`. It becomes:

> **2.** The writer is a **free function in the message's owning domain module** —
> `void xrr_<domain>_<verb>(XrrNetManager* mgr, …)`, declared in that module's header,
> defined in its `.cpp`, sending through `mgr->send_rpc_*()` / `mgr->send_to_host_*()`.
> Name it domain-first; never `xrr_send_*` / `xrr_relay_*` / `xrr_on_*` — that is the
> `xrr_engine_bridge.h` entry-point namespace, and five bridge functions already share
> names with manager senders in their own TUs (§4.4 item 4).
> It goes on `XrrNetManager` only if it must touch manager-private state — and adding
> a public accessor to satisfy this rule does not count. Say which private, in the
> declaration comment.

The rule invents nothing: 28 files already send this way, 85 functions already take the
pointer, 30 senders were already re-filed exactly like this, and nine module headers
declare the shape verbatim (`xrr_player_sync.h`, `xrr_peer_pstor.h`,
`xrr_telekinesis_sync.h`, `xrr_heli_sync.h`, `xrr_artifact_sync.h`,
`xrr_world_mdata.h`, `xrr_corpse_sync.h`, `xrr_physics_sync.h`, `xrr_ai_broadcast.h`).
C0 also edits ADR-001's Step 2 twice: one sentence recording the regrowth
measurement, and one clause scoping its "no new files / do not create new modules"
rule to **orphan fields** — fields whose logic lives elsewhere — with a complete
domain (logic + serializer + wire pair + state travelling together) as the named
exception and the teleport module (§3.4) the worked example. Without that clause the
ADR reads as a flat ban the next reader will cite against commit C7 — or as licence
for the next orphan-field module. C0 is a docs-only commit and can land at any point;
it is filed first so the rest of the programme reads as the rule plus its existing
precedent.

### 3.3 The narrow Step 2 moves — land verbatim (commits C2–C6)

The five commits of `xrr_step2_netmanager_shrink.md` §5 land unchanged, in their
order, with their review methods and gates. They are not re-derived here; that doc's
§2.1–§2.6 tables are the enumerations of record, re-verified at f2aec5090. What this
grounding adds to their case:

- The state-touch census confirms K3 (peer-report) is the **cleanest cluster in the
  class** — 14 members whose only outside touchers are `end_session`'s reset block and
  `update`'s poll call — independently of the destination-module argument the narrow
  doc made.
- `m_player_sync` is confirmed as a cluster with **zero owning methods** on the manager
  (11 of 14 external sites already in `player/xrr_player_sync.cpp`).
- Together the five commits remove ~14 hand-written reset rows from `end_session`'s
  member-reset region and replace them with named module resets — a direct shrink of
  the K5 latch pool's hand-maintained surface (26 → ~11 hand-reset members).

Resequencing relative to the narrow doc: **C1 (the deletion) is the first code
commit** — it is the only commit changing the class's polymorphism and deserves an
isolated bisect point, and every later header diff is cleaner without the base clause.
Within C2–C6 the narrow doc's internal order holds (peer-var after peer-report; health
droppable).

### 3.4 One new module: `sync/xrr_teleport_sync.{h,cpp}` (commit C7)

The one place the data justifies a new file — and the one large section of the first
draft that adversarial review verified **in full, with no findings**. What moves is
not orphan fields; it is a **complete domain**: the `TELEPORT_ALL` /
`PEER_TELEPORT_REQUEST` wire pair, its private serializer, its dedup state, and its
Lua entry points.

- Methods (all of `send.cpp:2337-2442`): `apply_teleport_filtered` (`:2357-2392`),
  `send_teleport_all` (`:2394-2409`), `send_teleport_request` (`:2411-2421`),
  `handle_teleport_request` (`:2423-2442`), plus the TU-static
  `xrr_write_teleport_payload` (`:2346-2355`, **no other user**) and the two
  `static constexpr` dedup thresholds (`:2343-2344`).
- Fields: `m_last_tp_dest`, `m_last_tp_ms` (`h:1049-1050`) — grep-confined to those two
  header lines plus `send.cpp:2378-2382`. They become namespace-scope statics above
  their only readers (`Fvector` is an aggregate, so `s_last_tp_dest{}` is
  constant-initialized — no static-init-order hazard; and `destroy()` is called only
  from `xrr_net_global_shutdown`, so member→static changes no observable lifetime).
- Manager privates → public equivalents, all pre-existing: `m_is_host` → `is_host()`;
  `m_players.peers().empty()` → `get_player_manager()->peers().empty()` (`h:56`);
  `send_rpc_all` (`h:825`); `send_to_host_reliable` (`h:842`). **Zero new accessors** —
  review confirmed the four bodies touch no other member.
- **Call sites (complete, 4):** `net/xrr_net_rpc.cpp:488` (`handle_teleport_request`),
  `:502` (`apply_teleport_filtered`), and the two adapter bodies
  `net/xrr_net_script.cpp:974, :985` — both already take `XrrNetManager* mgr` as their
  first parameter, so the `.def("SendTeleportAll", …)` / `.def("SendTeleportRequest", …)`
  lines (`:1045-1046`) are untouched. Both caller TUs gain
  `#include "../sync/xrr_teleport_sync.h"`. Plus 4 header declarations (`h:662-672`)
  and the 2 field lines deleted — and the comment on the `struct XrrReader;`
  forward-declaration at `h:29`, which names `handle_teleport_request` as its reason,
  updates or goes with it (`XrrReader` is still needed by other declarations; check at
  commit time). One further textual reference exists — a prose comment naming
  `apply_teleport_filtered` at `net/xrr_net_level_change.cpp:929` — which needs no
  edit since the function keeps its name minus the class prefix; noted so the
  "complete, 4" count above is honest about being a *call-site* count.

Why a new file is not the "invent a module for orphan fields" ADR-001 refuted: that
rejection targets fields whose *logic lives elsewhere*. Here the fields are the smallest
part of the move; the logic, serializer and wire pair all travel together, and the
narrow doc's §3 rejection of this move was made under its own no-new-files constraint —
explicitly a filing objection, not a cohesion one. Size is no objection either:
`sync/xrr_sound_send.cpp` is 25 lines, `xrr_encyclopedia_sync.cpp` 68,
`xrr_achievement_sync.cpp` 96 — a ~120-line teleport module is a median `sync/` module.

The never-reset dedup state (§7, finding 1) is **not fixed in this commit**. After C7
the module *can* grow `xrr_teleport_session_reset()` as its own one-line, separately
argued behavior change; folding it in would make the migration un-bisectable.

### 3.5 What stays on `XrrNetManager`, named

| Stays | Why |
| --- | --- |
| **K4 — transport, GNS handoff, session establishment** (21 defs; 18 members, all manager-TU-confined) | The only cluster with a *physical* reason to exist. The mutex + pending vectors + six atomics + `m_nickname_hello` are one indivisible producer/consumer pair across the GNS-thread/main-thread boundary; `on_connection_changed`'s own comment forbids touching `m_players`/`m_poll_group`/`m_is_host` from the callback thread. Not even grouped into a nested struct: ~60–70 renames in the most delicate TU would buy nothing enforceable — the members are already contiguous (`h:1167-1219`) under an explanatory comment. |
| **K5 — join/boot/level-change latch pool** (23 defs, 26 → ~11 hand-reset members after commits C2–C6) | Cannot split (§4.2) and has no destination. It is the manager's own domain. Its residual defect class — a missed reset in one of four hand-maintained scopes — is closed only by Step 1's declared lifecycle contract, which stays deferred; nothing here substitutes for it, and this doc says so rather than pretending a move would. |
| **K1 — the routing primitives** (14 public + the private `ready_conns` helper) | The public 14 are the class's actual contract: 285 `is_host` + 123 `is_session_active` + ~230 primitive call instances from 60 files. Thread-affine too (`ready_conns` returns a main-thread-only static scratch buffer). Relocating them is the `INetManager` growth path. |
| **K2 — the 96 domain senders** | Stateless, so location closes no defect; relocation failed adversarial review on five independent grounds (§4.4). The filing rule (C0) is the whole fix for the only measured problem, which is the growth *rate*. |
| **K11 — `update()` / `tick()` / `end_session()`** (446 + 225 + 7 lines, ~62 of 89 members reached; `update` calls `end_session`, so its closure is a superset) | A transitive closure over the whole class — a sequencer and a reset schedule, not an owner. Extracting them means extracting everything. Their weight is Step 1's problem, not a location problem. |
| **The owned sub-objects** (`m_players`, `m_client`, `m_server`, `m_rpc`, `m_peer_db`, `m_dummies`, `m_mirrors`, `m_online_bulk`, `m_npc_inv_queue`, `m_ai_broadcast`, `m_phys_broadcast`, `m_corpse_broadcast`) | Already encapsulated in their own types; the 2026-05 decomposition proved this shape holds. |
| **The two reflexive guards** (`m_applying_remote_info_portion`, `m_applying_remote_achievement`, public) | Written by one module's RAII scope, read by another; no owning module exists. The narrow doc's §2.6 "leave them alone" is now twice-derived. |
| **`m_show_marks`, `m_sched_peer_views`, `m_pending_actor_shots`** | Caches/accumulators whose producer and consumer sit in different clusters; moving the field splits the pair, moving the producer needs new accessors. Re-tested, re-rejected. |
| **`m_L`, `m_had_peers`, `m_last_update_frame`, `m_news_broadcast`, `s_instance`, the routing union** | Cross-cutting or fully encapsulated. The union *is* the manager. |
| **The singleton** (`get()`, 401 sites) | No seam here removes it and none pretends to. Code that passes the manager takes `XrrNetManager*` because that is the existing idiom — a filing decision, not a decoupling win. Removing the singleton is a different, larger question this programme does not open. |

---

## 4. Negative results — what does not separate, and what failed review

These cost as much extraction effort as the positive results and bound any future
attempt; a cluster map without them would mean the analysis fit the data to a
conclusion.

### 4.1 `update()`/`end_session()` defeat the strict separation test for everything

Together they reach ~62 of 89 members; `end_session` alone touches 50 directly. Every
"cleanly owned" member above is technically shared with them. The design exempts them
as the lifecycle cross-cut — which is precisely the exemption Step 1's `XrrSubsystem`
descriptor would formalize. Without that exemption the cluster map degenerates to one
cluster.

### 4.2 Join and level-change are one cluster, not two

Eight latches are written by both sides (`m_game_loaded`, `m_broadcast_resume_at`,
`m_deferred_client_ready`, `m_pending_world_sync`, `m_join_bulk_received`,
`m_join_complete`, `m_level_change_in_flight`, `m_host_post_transition`);
`set_game_loaded` alone writes 12 members spanning both halves; the header states the
mechanism outright (`h:1013-1020` — a transition is implemented as a re-join). Any
join-vs-level split is rejected. Likewise transport does not separate from peer/mirror
teardown: `drain_pending_disconnects` (`:442-502`) touches the thread-handoff state,
then `m_players`/`m_peer_db`/`m_ai_broadcast`, then calls `release_peer_proxy`
(→ `m_dummies`, `m_mirrors`) and `clear_client_ready_redirects` — one body spanning
four clusters, because a disconnect is inherently a cross-cluster event.

### 4.3 A sender class / grown send interface is rejected

The growth path reproduces `INetManager` (§3.1). Per-domain sender *sub-clusters* are
not state clusters either: all 96 share exactly one state set (the routing union); a
"quest sender" and a "weather sender" are indistinguishable by state. They separate by
destination *module* — a filing question, answered by C0, not a structure question.
Registries do not separate from their derived caches (`m_show_marks`,
`m_sched_peer_views`), and the reflexive guards have no owner. Grouping the GNS
handoff into a nested struct is also rejected: ~60–70 identifier renames in the
class's most delicate TU, producing a diff no static gate can distinguish from a
semantic edit, buying nothing the existing contiguous block and mutex don't provide.

### 4.4 Sender relocation — proposed, costed, and killed in adversarial review

The first draft of this doc carried three commits relocating 24 senders that passed a
four-part mechanical test (single-module callers; no internal callers; no Lua
references; public-API-only bodies) — 11 of them already *defined* in
`sync/xrr_alife_send.cpp` / `sync/xrr_grenade_send.cpp` and held on the class only by
a header declaration. Adversarial review killed the commits on five independent
grounds, each verified against the tree:

1. **The "public-API-only" claim was false for five of the 24.**
   `rpc_entity_offline` (`alife_send.cpp:93-107`), `rpc_peer_npc_killed` (`:116-123`)
   and `rpc_disguise_suspicion` (`send.cpp:677-690`) call `m_rpc.send_reliable` /
   `send_unreliable` directly — and **`m_rpc` has no public accessor**;
   `send_npc_weapon_change` touches `m_ai_broadcast` and `rpc_request_name_change`
   touches `m_client` (those two have accessors, but the rewrite is still not a
   prefix-drop). Worse, the obvious substitutions change behavior:
   `rpc_entity_offline` is deliberately **UNGATED** (its own comment) — routing it
   through `send_rpc_all` adds `ready_conns`' `is_ready` filter and drops the message
   for exactly the mid-rejoin peer it exists for; and `send_to_host_reliable` is *not*
   an `m_rpc` wrapper (it builds its own packet against `SteamNetworkingSockets()`
   with different failure logging), so it is not a neutral stand-in either. The
   behavior-neutral route exists (`send_rpc_to_conn(get_client()->connection(), …)`)
   but is a **rewrite, not a move**, and fails the static review gate that makes the
   rest of this programme reviewable without a build.
2. **The mechanical test was applied inconsistently.** `rpc_entity_released` has an
   unqualified internal caller inside `XrrNetManager::release_peer_proxy`
   (`peer_proxy.cpp:747`) and three caller TUs — failing the same criteria for which
   `rpc_disguise_mirror` was rejected (which itself has four callers, not the two the
   draft listed: also `relation_sync.cpp:1050, :1086`).
3. **Five destination headers do not exist** (`xrr_alife_send.h`, `xrr_grenade_send.h`,
   `xrr_sound_send.h`, `xrr_time_authority.h`, `xrr_rpc_npc_hit.h`) — the commits
   would have created files while the doc claimed the teleport module was the only
   file-creating commit, and none of those files was justified by a state cluster.
4. **The `xrr_<name>` naming rule collides with five existing engine-bridge
   functions** defined in the very destination TUs (`xrr_send_grenade_throw`,
   `xrr_send_player_grenade_throw`, `xrr_send_npc_script_anim`,
   `xrr_send_npc_script_anim_clear`, `xrr_relay_npc_hit_to_peer`) — producing same-TU
   overload sets where the engine-facing entry point and its implementation share a
   name.
5. **The boundary was drawn by naming, not by state.** The peer-anim family
   (`send_peer_anim` at `h:103`; its five thin forwarders at `h:104-108`) would have been split by
   caller incidence — `rpc_peer_anim_torso_item` into `player_sync` because its one
   caller sits there, `rpc_peer_anim_cancel` kept because "wounded is not the anim
   domain" — caller-location for one, domain-ownership for the other. And the
   relocated bodies are one-line wrappers; simplicity-first says a one-line forwarder
   next to its only caller should be inlined or left alone, not moved across a file
   boundary.

Since all 24 are stateless, the commits closed no defect — their claimed value was
"precedent for the C0 rule", and a rule that already has 28 files, 85 functions, 30
prior re-filings and nine headers declaring the shape does not need manufactured
precedent. **Mass relocation of all 96 fails harder** (48 of them have exactly one
caller — a Lua adapter — and no C++ destination module exists; filing them means
inventing modules per orphan *method*, ADR-001's rejected pattern generalized).

**What survives from this line of work:** the finding that 11 senders already live in
domain TUs and are class members in name only — a real observation, recorded here for
whoever touches those files with a reason of their own, contingent on first choosing a
non-colliding naming convention and an honest route for the `m_rpc` bodies. And the
C0 rule itself, which is the entire fix for the only measured problem. (The "48 of
96" measurement method is in the data pack, §H.)

---

## 5. Execution

Branch `step2-netmanager` off `architecture-cleanup`. Eight commits; each is one seam,
so a bisect lands on a single decision. **Static review gate for every code commit:**
the diff must be a move — deleted and added line sets match under "prefix dropped /
`mgr->` inserted / `m_x` → `s_x`"; anything else needs its own argument in the commit
message. C1 has one argued exception (devirtualization, §3.1).

| # | Commit | Contents | Review method |
| --- | --- | --- | --- |
| C0 | docs: filing rule for new senders | §3.2 — CLAUDE.md step-2 rewrite (incl. the bridge-namespace and no-accessor-workaround clauses) + the two ADR-001 edits (regrowth measurement; "no new files" scoped to orphan fields) | Read the rule against the nine module headers that already declare the shape. Docs-only; may land at any point |
| C1 | delete `XrrSendChannel` | §3.1's edit list, nothing else | `grep -rn XrrSendChannel src/xrGame` → nothing; `sync/xrr_online_bulk.h`'s three reverted lines diffed against `git show 5e2ba3628^` — byte-identical; exactly 4 `override` tokens removed with no other signature change; the include dropped is `:8`, and `:7` (`xrr_net_rpc.h`) is untouched; `xrr_gns_lane_separation.md` §5 updated |
| C2–C6 | the narrow Step 2's five commits, verbatim | `xrr_step2_netmanager_shrink.md` §2.1–§2.6 | That doc's §5 review column, unchanged (16-row table check; ≤8-site lists; 13-row field table + reset-block line diff; adapter-bind confirmation; 3-site health check) |
| C7 | teleport sync becomes its own module | §3.4: new `sync/xrr_teleport_sync.{h,cpp}`; block `send.cpp:2337-2442` moves; 4 call sites edited + 2 includes added; 4 decls + 2 fields leave the header; **no reset added** | Moved block diffed against `git show HEAD~` `:2337-2442` — only permitted deltas are prefix drop, `mgr->` on the four public calls, `m_last_tp_*` → `s_last_tp_*`; post-condition `grep -rn m_last_tp src/xrGame` → nothing; `.def` lines `:1045-1046` unchanged; `h:29` `XrrReader` fwd-decl comment checked |

Order constraints: C1 is the first *code* commit (isolated devirtualization bisect
point; cleaner header diffs after). Within C2–C6 the narrow doc's order holds; its
commits 4 (peer-var) and 5 (health) stay individually droppable, as that doc states.
C7 is independent of everything after C1 and goes last as the only file-creating
commit; it is individually droppable.

**Build:** the user builds; nothing here is testable without one — every commit except
C0 changes linkage.

## 6. In-game gates (user-run, host + 1 peer)

Gates on state-moving commits end with a **second world entry** (level transition, or
quit-to-menu + re-host + rejoin) — a migration slip in this class is silent, and the
reset half only shows on re-entry. C1 moves no fields but its consumer's `reset()`
path is real, so it keeps the re-entry too.

| Commit | Flow | What a failure looks like |
| --- | --- | --- |
| C1 | Peer joins (the only path running `begin`/`add_entity`/`flush` — `xrr_peer_proxy.cpp:212-432`); then a level transition and a **second join** (exercises `reset()` — `xrr_net_level_change.cpp:62`, `end_session:1876`) | Loud: mirrors missing, duplicated, or wrong at join |
| C2–C6 | The narrow doc's §5 gate table, verbatim | As listed there |
| C7 | Host-initiated teleport with one peer inside the party radius (moves) and the flow re-run with the peer far away (does not move); peer-initiated teleport (request → host echo → originator applies from the echo, not locally); the same teleport fired twice within ~1 s (dedup swallows the second); then a **level transition and another teleport** — a wrong static's first symptom is a swallowed post-transition teleport | Teleport not applying, applying twice, or applying to out-of-range peers |

Merge to `architecture-cleanup` only after the gates pass. Per repo rule: no commit
before the user has tested in-game.

## 7. Findings recorded, not fixed

Behavior-neutral means neutral in both directions; these are inventory for ADR-001
Open item 3, not riders.

1. **`m_last_tp_dest`/`m_last_tp_ms` are never reset in `end_session`** (verified by
   full read of `:1659-1883`). Bounded consequence: a teleport within 1500 ms / 2 m of
   the previous *session's* last teleport is silently swallowed — practically
   unreachable, same shape as the `m_last_sent_rank`/`m_last_sent_rep` asymmetry. C7
   creates the place a reset can live; the reset itself is a separate argued commit.
2. **`m_pending_save_load_notify` is touched by no lifecycle root** — self-managing
   per its own comment (`h:967-971`); needs classifying, not fixing.
3. **`m_L` is never reset**, though the Lua VM restarts on disconnect (the reason
   `m_pending_error` exists). Whether it is re-seeded before next use was not traced.
   Since `lua_state()` (`h:480`) is public, the two Lua-collector senders
   (`rpc_anomaly_zones_sync`, `rpc_artifact_paths_sync`) are *not* blocked from a
   future relocation by it.
4. **`route_any_to_any` is public with zero external callers** (9 internal — a
   contract-tightening candidate for a touched-anyway pass), and **`ready_conns`**
   (private, `h:933`) **returns a main-thread-only static scratch buffer** invisible
   at call sites.
5. **`h:1187`'s mutex comment guards `m_nickname_hello`, declared 130 lines earlier
   outside the guarded block.** Moving the declaration is not free (member init order,
   `/W4`); record, don't ride.
6. **Eleven senders are `XrrNetManager::` in name only** — defined in
   `sync/xrr_alife_send.cpp` / `sync/xrr_grenade_send.cpp` with the class contributing
   nothing but a header declaration. Relocation was rejected (§4.4); the observation
   stands for whoever next works in those files.

## 8. Interaction with the other steps

- **Step 1 (deferred, `8c67fdeba`):** nothing here depends on it; nothing revives it.
  The programme shrinks its future job — `end_session` loses ~14 hand-written reset
  lines and gains 3 named module resets, and the §D4 net-health exception disappears —
  and makes its §4 migration map staler: **whoever revives Step 1 must re-run the
  extraction, not trust the map.** Step 1's descriptor remains the only mechanism that
  closes K5's missed-reset defect class; this doc's moves are down-payments, not a
  substitute.
- **Step 3:** zero interaction — nothing moved is in the test harness's pure set.
- **Step 4 (landed):** zero interaction — no commit touches `XrrMsgType`,
  `xrr_msg_table.h`, a dispatch switch, or any payload. **No `XRR_PROTOCOL_VERSION`
  bump**; a peer built before this programme interoperates with a host built after,
  which is the cheap cross-version sanity check if a gate looks off.
- **Lua:** zero visible change across all eight commits. Narrow commit 3 converts two
  member-pointer binds to free adapters with identical names/arities/semantics; C1 and
  C7 touch no bind at all (the teleport `.def` lines bind adapters that already take
  `XrrNetManager*`).

## 9. Unsettled

- **The K5 latch pool keeps its defect class.** ~11 members still hand-reset in
  `end_session` after this programme, and only Step 1 closes the class of missed
  resets. This doc names the gap; it does not fill it. The trigger to revive Step 1 is
  a live teardown bug — at which point the job is smaller than it is today.
- **The filing rule's enforcement is social, not mechanical.** Nothing fails to
  compile when a sender lands on the manager. If regrowth continues at a measurable
  rate after C0, the next escalation (a lint, a review checklist line) is a new
  decision, not part of this one. The §4.4 rejection also means the rule starts with
  no fresh worked example — its 30 historical re-filings are the precedent. Baseline
  for re-measurement: 64 sender-shaped declarations at `5e2ba3628`, 121 at
  `f2aec5090` (regex in the data pack §H); re-run it at the next architecture pass,
  and a rising count is the rule failing.
- **The regrowth countings do not reconcile exactly** (premise 12: +57 by
  declaration-regex vs +47 by census diff). The conclusion — double-digit net monthly
  sender growth — survives either counting, but anyone re-measuring should state
  their regex, as both this doc's sources learned the hard way.
- **The 148 free `lua_*` adapters were audited member-wise, not method-wise.** The
  member-driven sweep finds every data access by construction and confirmed only the
  two public guard bools are touched; but which adapters would need edits if a *method
  beyond this doc's set* moved later remains unmapped (the narrow doc's same caveat,
  still open).
- **`m_L` across a Lua VM restart** (finding 3) is an unrun check — the one item here
  that might be a live bug rather than an inventory entry.
- **Build-time cost of C1** (72nd TU compiling the manager header) is accepted, not
  measured. If it ever matters, the flat free-function transmit header (§3.1) is the
  recorded mechanism that would take it back.
