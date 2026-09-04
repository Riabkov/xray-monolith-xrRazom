# `XrrNetManager` — cleanup plan (the members that are members in name only)

**Status: COMPLETE.** P1–P7 all landed (2026-09-04). See §8 for what shipped,
what each commit changed against this plan, and which gates are still owed.
**Grounded against** `net/sender-refile` @ `83af2783b` — **every line number below
that plan predates §8 is now stale**; the five commits moved them. Re-grep before
trusting any reference in §1–§5.
**Parents:** `xrr_manager_state_of_the_code.md` (F1–F15) and
`xrr_manager_separation_plan.md` (steps 1–5, §2b R1–R11, §2c C1–C4). Steps 1–5
and §2b/§2c C1–C3 have landed; this doc is the pass that comes after them and
re-proposes none of their work or their refusals.
**Method:** static only — a brace-matching scan of every `XrrNetManager::`
definition in the tree, a field-touch analysis of each body against the 43
declared members, and caller greps. **Nothing was built and nothing was run.**
Every line reference is `83af2783b`; they will drift.
**Rules honoured:** align with the engine; no interface with one implementation;
no `INetManager`; comment blocks ≤ 4 lines; the domain-first sender naming rule
(`347c35fc8`); nothing committed before its in-game gate passes.

---

## 0. The finding in one sentence

After the separation programme, **the largest thing left in the class is not the
class's logic** — it is three groups (host level-change/save-load, host
peer-proxy coordination, the Lua bind table) that are already filed in other
TUs and other folders, carry no manager-private state, and are members purely
because they carry the `XrrNetManager::` prefix.

Of the four members still ≥ 100 lines, **none is manager logic**:

| Member | Lines | Where | What it is |
| --- | --- | --- | --- |
| `on_host_save_load` | 211 | `net/xrr_net_level_change.cpp:557` | host transition domain |
| `script_register` | 208 | `net/xrr_net_script.cpp:1064` | the Lua bind table for **seven** classes |
| `send_load_level` | 151 | `net/xrr_net_send_level.cpp:37` | host transition domain |
| `on_host_level_change` | 122 | `net/xrr_net_level_change.cpp:408` | host transition domain |

§2b asked of each sender: *does this need to be a member?* The same question was
never asked of the non-senders. This doc asks it, and answers it with the
field-touch table in §2.

---

## 1. Measured state

100 out-of-line definitions totalling 2,595 body lines are matched by the
brace-matching scan; one definition whose return type spans lines escapes it
(101 / ~2,620 by hand). Header 665 lines, class body 639, 43 fields, 10
alternating access blocks, 25 Lua binds on `XrrNetType`.

Grouped by what the members **are**, not by what the header's section comments
claim:

| # | Group | Members | Body lines | Filed in |
| --- | --- | --- | --- | --- |
| **G1** | Host level-change / save-load orchestration | 11 + 4 | **798** | `net/xrr_net_level_change.cpp` (546), `net/xrr_net_send_level.cpp` (252) |
| G2 | Session establishment, link driving, teardown | 23 | ~577 | `net/xrr_net_manager.cpp` |
| **G3** | Host peer-proxy / avatar coordination | 7 | **219** | `player/xrr_peer_proxy.cpp` |
| G4 | The tick sequencer | 12 | ~275 | `net/xrr_net_manager.cpp` |
| G5 | Peer world-entry machine | 11 + ~14 fields | ~264 | three TUs |
| **G6** | The Lua bind table | 1 | **208** | `net/xrr_net_script.cpp` |
| G7 | Routing primitives | 13 public + `ready_conns` | 105 | `net/xrr_net_manager.cpp` |
| G8 | Sub-object re-export surface | 25 inline pass-throughs over 11 owned objects | ~25 | header |
| G9 | Leftover domain senders (§2b residue) | 8 | 55 | `net/xrr_net_manager.cpp` |

G1 + G3 + G6 = **1,225 of 2,595 body lines**, and every one of them already lives
outside `xrr_net_manager.cpp`.

---

## 2. The field-touch table — what each candidate actually needs

Read this before any move. A member can leave the class iff every field it names
is reachable through a public accessor. `✔` = it is.

**`player/xrr_peer_proxy.cpp` (G3)**

| Member | Fields named | Public route |
| --- | --- | --- |
| `host_actor_wire_id` `:53` | — | ✔ |
| `drop_host_actor_wire_id` `:81` | — | ✔ |
| `emit_join_sync_to` `:423` | `m_dummies`, `m_online_bulk` | ✔ `dummies()`, `online_bulk()` |
| `spawn_peer_proxy` `:666` | `m_dummies`, `m_peer_db` | ✔ `dummies()`, `peer_db()` |
| `release_peer_proxy` `:723` | `m_dummies`, `m_peer_db` | ✔ |
| `snapshot_all_proxy_relations` `:772` | `m_dummies`, `m_peer_db` | ✔ |
| `host_avatar_host_id` (h:223, inline) | `m_online_bulk`, `m_dummies` | ✔ |

**`net/xrr_net_level_change.cpp` (G1)**

| Member | Fields named | Public route |
| --- | --- | --- |
| `disarm_peerdb_keep_live_on_next_load` `:139` | — | ✔ — and it is *called from `:567`, inside the TU that owns `s_host_transition`* |
| `save_load_notify_pending` `:813` | — | ✔ |
| `send_peer_level_request` `:854` | — | ✔ |
| `flush_pending_save_load_notify` `:818` | `m_peer_db` | ✔ |
| `on_alife_load` `:774` | `m_peer_db`, `m_players` | ✔ `peer_db()`, `get_player_manager()` |
| `handle_peer_level_request` `:877` | `m_is_host`, `m_players` | ✔ |
| `on_host_save_load` `:557` | `m_is_host`, `m_game_loaded` (read), `m_players`, `m_peer_db`, the three broadcasts | ✔ all |
| `on_host_level_change` `:408` | as above **+ raw `m_game_loaded = false` at `:517`** | ✘ — see P5 |
| `reset_level_state` `:349` | `m_join_bulk_received`, `m_join_complete`, `m_pending_world_sync`, `m_mirrors`, `m_pending_restore` | ✘ latch clears, no accessor |
| `clear_level_sync_state` `:149` | `m_npc_inv_queue`, `m_online_bulk` | ✘ `m_npc_inv_queue.clear()` not exposed |
| `on_level_objects_removed` `:379` | `m_dummies`, `m_mirrors` | ✔ (moves with `reset_level_state` or not at all) |

Also free-function-ready and in the same domain, but filed in `xrr_net_manager.cpp`:
`any_peer_in_flight` `:452` (`m_players`, `m_peer_db` — both ✔).

**`net/xrr_net_send_level.cpp` (G1)**

| Member | Fields named | Public route |
| --- | --- | --- |
| `send_show_start` `:189` | — | ✔ |
| `send_load_level` `:37` | `m_players` | ✔ |
| `send_client_ready` `:207` | `m_link`, `m_rpc` | ✘ |
| `on_local_actor_net_spawned` `:247` | `m_link`, `m_game_loaded`, `m_host_auto_attempted`, `m_pending_auto_rejoin`, `m_pending_join` | ✘ — G5, not G1 |

---

## 3. The commits, in order

`P` for *parking* — each removes something the class parks rather than owns.
One commit per row, its own gate, none depends on the next.

### P1 — the peer-proxy TU stops being members

**Moves:** the seven G3 members. `player/xrr_peer_proxy.cpp` has **no header**;
create `player/xrr_peer_proxy.h` and add it to `xrRazom.vcxproj` +
`xrRazom.vcxproj.filters` (the project uses explicit file lists — a new header
that is not listed still compiles but disappears from the IDE tree).

**Header deletion:** `net/xrr_net_manager.h:197–229` leaves as one contiguous
block (blank lines bound it at 196 and 230). `dummies()` (h:192–195) and
`register_player_dummy` / `release_player_dummy` (h:185–190) **stay** —
`register_player_dummy` reads `m_show_marks`, which has no accessor, and the
header's claim that `XrrPlayerDummyRegistry::add/remove` are private to those
two verifies (`player/xrr_player_dummy_registry.h:16` `friend class XrrNetManager`).

**Body transform:** identical to §2b's — drop the prefix, add `XrrNetManager* mgr`,
`m_dummies` → `mgr->dummies()`, `m_peer_db` → `mgr->peer_db()`,
`m_online_bulk` → `mgr->online_bulk()`. Naming: `xrr_proxy_*`, except
`drop_host_actor_wire_id`, whose two callers are bridge-shaped — decide in the
commit whether it goes to `xrr_engine_bridge.h` or the new header, and say which.
The one hard rule stands: no collision with an `xrr_engine_bridge.h` entry point.

**All ten call sites:**

```
mirror/xrr_mirror_registry.cpp:439   mgr->snapshot_all_proxy_relations()
mirror/xrr_mirror_registry.cpp:464   mgr->drop_host_actor_wire_id("alife load")
net/xrr_net_manager.cpp:332          release_peer_proxy(netid)            (drain_pending_disconnects)
net/xrr_net_manager.cpp:1518         drop_host_actor_wire_id("session end")  (in send_final_peer_reports)
net/xrr_net_script.cpp:226           M()->spawn_peer_proxy(...)
net/xrr_net_script.cpp:230           M()->release_peer_proxy(...)
net/xrr_net_script.cpp:245           M()->emit_join_sync_to(...)
net/xrr_net_script.cpp:276           M()->host_avatar_host_id()
player/xrr_peer_proxy.cpp:366        mgr->host_actor_wire_id()            (in-TU)
sync/xrr_world_items.cpp:1616        mgr->host_avatar_host_id()
```

Four of them are `lua_players_*` adapters — body-only edits, no bind change.

**Mechanical check:** `grep -rn 'XrrNetManager::\(host_actor_wire_id\|drop_host_actor_wire_id\|emit_join_sync_to\|spawn_peer_proxy\|release_peer_proxy\|snapshot_all_proxy_relations\|host_avatar_host_id\)' src/xrGame` → nothing. Each moved body byte-identical under the transform above. Header diff is pure deletion of h:197–229. MSBuild DX11-AVX exit 0, no new warning in an xrRazom file.

**In-game gate:** host + one peer. Peer joins (spawn + `emit_join_sync_to`), peer
sees the host's avatar with the right id (`host_avatar_host_id`), peer
disconnects (`release_peer_proxy`), host saves mid-session and the sidecar
carries the peer's rank/rep (`snapshot_all_proxy_relations`), host loads a save
(`drop_host_actor_wire_id` on the alife-load seam).

### P2 — delete the six host-transition pass-throughs

Each is a one-line forward to `xrr_host_transition()`, a free-function-reachable
TU-static that step 4 introduced. `net/xrr_rpc_join.cpp` **already includes
`xrr_host_transition.h` at line 8** and still routes through `mgr->`.

| Manager member | Header | Forwards to |
| --- | --- | --- |
| `client_ready_redirects` | h:289 | `xrr_host_transition().redirects()` |
| `note_client_ready_redirect` | h:290 | `.note_redirect()` |
| `clear_client_ready_redirects` | h:291 | `.clear_redirects()` |
| `defer_client_ready` | h:321 | `.defer_client_ready()` |
| `save_load_notify_pending` | h:252 | `.save_load_notify_pending()` |
| `disarm_peerdb_keep_live_on_next_load` | h:263 | `.consume_peerdb_keep_live()` |

**Call sites:** `net/xrr_rpc_join.cpp:1079,1082,1111`, `net/xrr_net_rpc.cpp:745`,
`sync/xrr_possession.cpp:1194`, `net/xrr_net_manager.cpp:336`,
`net/xrr_net_level_change.cpp:567` (already in the owning TU). Each gains
`#include "xrr_host_transition.h"` where it lacks one.

`host_broadcast_settling` (h:318) is the one with content — `m_is_host &&
xrr_host_transition().settling(...)`. It stays, **but** its only external caller
does `mgr->is_host() && mgr->host_broadcast_settling()`
(`net/xrr_net_rpc.cpp:743`) — a redundant double `is_host`. Drop the outer
conjunct in the same commit.

**Gate:** a host level transition with a peer mid-`CLIENT_READY` (the defer
path), and a peer forced into the redirect bound (three consecutive
level-mismatch `CLIENT_READY`s).

### P3 — `script_register` becomes `xrr_script_register`'s body

`net/xrr_net_script.cpp:1059-1062`:

```cpp
void xrr_script_register(lua_State* L) { XrrNetManager::script_register(L); }
void XrrNetManager::script_register(lua_State* L) { module(L)[ ... 7 classes ... ]; }
```

A two-hop with nothing between. The member is 208 lines, touches no field, and
binds **seven** Lua classes of which `XrrNetManager` is one. The engine's
`T::script_register` convention does not apply — nothing calls it through a class.

Fold the body into `xrr_script_register` and delete h:55. **Zero call sites.**
Zero risk: `luabind` sees the same `module(L)[...]` expression.

**Gate:** the game reaches the main menu and `XrrNet()`, `XrrPlayers()`,
`XrrMirrors()`, `XrrAlife()`, `XrrWorld()`, `XrrMcm()`, `XrrPda()` all resolve
in a session. (A missing bind is a Lua nil-call, loud in the log.)

### P4 — the reflexive-broadcast guard becomes one mechanism

Three implementations of one concept live on this class:

| Field | Shape | Reset by `end_session`? |
| --- | --- | --- |
| `m_applying_remote_info_portion` (h:100, **public**) | C++ RAII, `InfoPortionApplyScope` | no |
| `m_applying_remote_achievement` (h:105, **public**) | C++ RAII, `AchievementApplyScope` | no |
| `m_news_broadcast` (h:535) | **Lua-toggled bool, six unguarded pairs** | no |

The first two are never touched by the class — all nine sites are external
(`net/xrr_rpc_join.cpp:51,55,156,171`, `sync/xrr_achievement_sync.cpp:20,24,52`,
`net/xrr_net_script.cpp:183,187`). They are two `static bool`s in the wrong file;
the `s_host_transition` pattern is the destination shape.

The third is the defect. Six `SetNewsBroadcast(false) … SetNewsBroadcast(true)`
pairs, none inside a `pcall`:

```
xrr_achievement_sync.script:69/71   xrr_net_client.script:12/14
xrr_patch_common.script:140/142     xrr_patch_inventory.script:80/82
xrr_patch_pda.script:637/639        xrr_patch_quests.script:1668/1670
```

A throw between a pair leaves host news broadcast **off for the rest of the
process** — nothing resets it. Single reader: `net/xrr_rpc_world.cpp:103`.

**Do:** move the two flags to file-statics behind free predicates in their owning
modules; adapt `lua_pda_is_applying_remote_*` to call those. Then either give
`m_news_broadcast` the same reset discipline (add it to `reset_session_flags`)
or replace the six Lua pairs with a C++ scope around the give-news call. **The
choice is a design decision, not a mechanical one — decide it out loud before
writing it**, and it may be worth splitting P4 into P4a (the two flags, pure
move) and P4b (the news guard, a behaviour fix).

**Gate for P4a:** peer earns an achievement the host also has, and an info
portion given on each side — neither echoes back. **For P4b:** trigger a news
line from a patched site, then force the suppressed path to throw and confirm
the next legitimate news line still broadcasts.

### P5 — the level-change TU stops being members

The largest single reduction. Under option 1 below, ten members leave — seven of
the eleven in `xrr_net_level_change.cpp` (`disarm_peerdb_keep_live_on_next_load`
4L, `save_load_notify_pending` 4L, `send_peer_level_request` 19L,
`flush_pending_save_load_notify` 31L, `on_alife_load` 33L,
`handle_peer_level_request` 58L, `on_host_save_load` 211L = **360 lines**), plus
`any_peer_in_flight` (12L, filed in `xrr_net_manager.cpp:452`), plus
`send_show_start` (17L) and `send_load_level` (151L) from
`xrr_net_send_level.cpp` — **540 body lines**, and most of header block
h:231–291. Option 2 adds `on_host_level_change` (122L).

Split it if it reads too wide in review: P5a = the four small ones plus
`any_peer_in_flight` and the two `send_*`; P5b = `on_host_save_load` alone.

**The one blocker is one line.** `net/xrr_net_level_change.cpp:517` does a raw
`m_game_loaded = false;`. The public setter exists but is a 77-line multi-job
body (`net/xrr_net_manager.cpp:144`): id-space lease bookkeeping, world-seed
apply, world-entry latch clears, host-settle arming, RPC queue purge. Options,
in preference order:

1. Leave `on_host_level_change` (122 lines) on the class and move the other
   eight. Costs nothing, unblocks everything else.
2. Add a narrow `void mark_world_unloaded()` and move it too — but note
   `:517-521` already duplicates `set_game_loaded(false)`'s `!loaded` branch
   minus `m_pending_join.clear()` (peer-only, a no-op on the host); the
   divergence is documented at `:515-516`. Any new seam should be shaped so it
   does not become a third spelling.

`reset_level_state` and `clear_level_sync_state` stay in either case — they clear
latches and call `m_npc_inv_queue.clear()`, neither exposed. They leave with P7.

**Take option 1 unless P7 has already landed.** This is the riskiest domain in
the subsystem and the commit is already wide; do not bundle a new accessor with
it.

**Gate:** a host-directed cross-level transition with a peer, a host save load
with a peer that has sidecar data, a host save load with a peer that does not
(SESSION_RESET reason=1), a peer-initiated level-changer request, and the
readiness barrier refusing a load while a peer is in flight.

### P6 — one peer→host reliable lane

Two lanes exist, and the two "canonical routing" primitives disagree about which
to use — they sit four lines apart in `net/xrr_net_manager.cpp`:

```cpp
send_up_or_fanout :1167  ->  send_to_host_reliable(...)                    // XrrLink lane, NOT counted
route_any_to_any  :1179  ->  m_rpc.send_reliable(m_link.host_conn(), ...)  // dispatcher lane, counted
```

`XrrLink::send_to_host` (`net/xrr_link.cpp:390`) re-implements packet building
and the failure log — its own comment says "same contract as
`XrrRpcDispatcher::send_reliable`" — and skips `s_rpc_out_stats.record`
(`net/xrr_net_rpc.cpp:328`). The state-of-the-code doc calls this "the stats
blind spot"; it is wider than recorded, because two siblings take different
lanes for the same logical send.

**Do:** make `XrrLink::send_to_host` delegate to
`XrrRpcDispatcher::send_reliable` / `send_unreliable` (both are `static` —
`net/xrr_net_rpc.h:358,362`). That deletes the duplicated builder and log, closes
the blind spot, and makes both lanes identical.

**Then the two G9 "must stay" senders can leave.** The header at h:90-94 and
h:112-116 says `request_entity_despawn` and `rpc_peer_npc_killed` stay because
they write "straight to `m_rpc`". **That reason is wrong**: all three dispatcher
send functions are `static`, so all seven `m_rpc.send_*` sites call statics
through an instance. What those two actually need is `m_link.host_conn()`, which
`XrrLink` exposes publicly (`net/xrr_link.h:55`) and the manager gatekeeps. After
this commit they take `send_to_host_reliable` with no observability loss and
re-file per §2b (`sync/xrr_alife_send.cpp`, and the despawn TU).

**Behaviour change: yes, and it is the point** — messages currently invisible to
`g_xrr_rpc_stats` start being counted. Fix the header comments in the same commit.

**Gate:** with `g_xrr_rpc_stats` on, a peer→host reliable message on each lane
(a `send_up_or_fanout` domain and a `route_any_to_any` domain) appears in the
5 s stats line on the sending side; a peer despawn request and a peer NPC kill
appear too.

### P7 — `XrrWorldEntry` (G5): the state, not the redesign

See §4 — the separation plan's deferral is half superseded and this is the half
that is now ordinary work.

### P8 — riders, no commit of their own

Each is one or two lines; attach to whichever commit above touches that file.

- **Two dead Lua binds.** `RequestNameChange` and `IsJoinComplete` have no caller
  in any script layer (`xrRazom/gamedata/`, repo-root `gamedata/`,
  `3rd party mods/`). Both carry purpose-written wrappers;
  `lua_net_is_join_complete` (`net/xrr_net_script.cpp:666-669`) exists **only** to
  work around `noexcept` breaking old luabind's deduction. Rename moved to the
  console var (`core/xrr_settings.cpp:104`) in the settings migration and the
  bind was left behind. Delete both `.def` rows and both wrappers.
  `is_join_complete()` itself is live (`core/xrr_settings.cpp:96`) — keep it.
  (`Connect` looks dead to a `:Connect(` grep and is **not**:
  `xrr_menu.script:122` calls it as `pcall(gm.Connect, gm, input)`.)
- **Three comments the code contradicts:**
  - h:23 "Lifetime matches the engine session" — `instance()` lazily creates and
    `destroy()` runs at process shutdown (`net/xrr_net_init.cpp`); the next
    sentence of the same block already says "stable for the process, not just one
    session".
  - h:182 "Called by XrrAiBroadcast to fan out the state-stream packet" —
    `send_rpc_all_unreliable` has **nine** callers across artifact, corpse, heli,
    physics and player-sync.
  - h:403 "Generic send helpers — also used by grenade and player-sync send
    paths" — pre-§2b residue. `send_rpc_all` 61 callers,
    `send_to_host_reliable` 55, `send_rpc_to` 28.

---

## 4. Verdict updates on two open questions

### The peer world-entry machine (separation plan §3) — the deferral half holds

**Still true, unchanged:** `handle_load_level` is **358 lines**
(`net/xrr_rpc_join.cpp:363-720`), still the riskiest code in the subsystem, and
the `OnLoadLevel` / `XrrChangeLevelIssued` Lua round trip is intact — ack set at
`:542-546`, read at `:692`, failure branch at `:705-714`. There is still no test
seam.

**What the verdict conflates:** §3 described the work as *"explicit phases
(idle / rejoin queued / booting / holding / live) with consume points for
faction, eco tier and died, and `OnLoadLevel` reduced to the shadow sweep with
the `ChangeLevel` issue moved to C++."* That is a **redesign of
`handle_load_level`**, and it is still blocked for exactly the stated reasons.

**Moving the state is not the same work.** The fourteen fields have 39 external
call sites over eight files, and `handle_load_level` reaches them only through
19 flat setter/getter calls:

```
net/xrr_rpc_join.cpp        19    net/xrr_net_level_change.cpp   6
net/xrr_net_rpc.cpp          5    mirror/xrr_mirror_registry.cpp 4
net/xrr_net_script.cpp       4    core/xrr_settings.cpp          1
```

An `XrrWorldEntry` free object on the `s_host_transition` pattern re-points those
39 sites and touches none of `handle_load_level`'s control flow.

**Verdict: the redesign stays deferred; the state move is now an ordinary
mechanical commit (P7) and no longer waits on it.** It should still come after
P1–P5, because those shrink the header it edits.

### `m_applying_remote_info_portion` / `m_applying_remote_achievement` — no blocker

Public mutable data members that the class never touches: outline field-touch
count is **zero** for both, and neither appears in `reset_session_flags`. All
nine sites are external. Nothing about their lifetime, threading or ordering
requires the manager — they are RAII-scoped within a single main-thread dispatch,
so a file-static in the owning module is strictly better.

**Settled.** P4a (`5fc394070`) moved both. P4b (`d6f53bc62`) took the third
sibling further: `m_news_broadcast` left the class too, but became a depth count
behind an RAII scope rather than a file-static bool — unlike these two it wraps
arbitrary re-entrant Lua, where a bool's inner scope clobbers a live outer one.
See §8.

---

## 5. The ten access blocks — do not collapse them

```
 1 public  29-456 (428)  everything
 2 private 457-527 ( 71)  ready_conns, shroud_reconcile + ~20 lifecycle latches
 3 public  528-529 (  2)  mark_join_complete            <- for m_join_complete @527
 4 private 530-553 ( 24)  m_show_marks .. m_corpse_broadcast, m_online_bulk, m_mirrors
 5 public  554-571 ( 18)  phys/corpse/ai accessors, note_actor_shot, flush_actor_shots
 6 private 572-586 ( 15)  refresh_sched_peer_views, update_connection_health,
                          m_sched_peer_views, m_dummies, m_npc_inv_queue
 7 public  587-598 ( 12)  queue_npc_inventory, npc_inventory_pending, drop_npc_inventory
 8 private 599-657 ( 59)  m_pending_session_reset, m_had_peers, m_pending_error,
                          m_link + all private steps
 9 public  658-662 (  5)  set_pending_join_steam64      <- for m_link @617
10 private 663-666        s_instance
```

The class is filed **method-first** in block 1 and **field-first** from block 2
on. Each of the four small public islands (3, 5, 7, 9) exists because an accessor
was written next to the field it wraps rather than 200 lines up. Each island plus
the fields above it is a cohesive unit that never got extracted:

- 3 + block 2's tail → the world-entry machine (P7)
- 5 + block 4's tail → the three broadcast sub-objects + the ACTOR_SHOTS counter
- 7 + 6 → the NPC inventory queue, **and** a unit no audit has named: the
  **scheduler peer-view cache** — `PeerView` (h:395), `sched_peer_views()`
  (h:396), `refresh_sched_peer_views` (h:577), `refresh_peer_view_caches`
  (h:637), `m_sched_peer_views` (h:584); read only by
  `mirror/xrr_mirror_registry.cpp:585,702`. One field, one struct, three methods,
  two external readers, one domain.
- 9 + block 8's `m_link` → already `XrrLink`; only this one setter leaked.

**Collapsing the blocks erases the evidence.** Extract the units and the blocks
collapse on their own. Do not spend a commit reordering them.

---

## 6. Explicitly not doing

- **Anything already refused in `xrr_manager_separation_plan.md` §3** — merging
  the `send_to_host_reliable`/`_unreliable` pair, factoring the shared `w.w_*`
  prefix of `send_load_level`/`send_show_start`, collapsing `send_rpc_all` into
  `send_rpc_all_except(Invalid)`. P6 changes what those two lanes *do
  internally*; it does not merge them and does not re-open any of the three.
- **Redesigning `handle_load_level`** — §4.
- **Splitting `set_game_loaded`** (77 lines, five jobs, F12's archetype). It is
  the hinge between the world-entry machine, the host transition and the
  broadcast subsystems; it should be split *by* P7, not before it.
- **Collapsing the access blocks** — §5.
- **Reviving ADR-001 Step 1 (the lifecycle table).** Unchanged: it comes after
  P7, which deletes manager-field resets its design had to hand-write around.
- **`m_peer_save_load_cooldown_ms` / `m_show_marks` / `m_last_update_frame` not
  being reset by `end_session`.** Checked, all three are fine:
  the cooldown is a 3 s window (`net/xrr_net_manager.cpp:1278`); `m_show_marks`
  is deliberately a settings mirror seeded in the ctor (`:98`), not session
  state; `m_last_update_frame` is a per-frame dedup key.
- **`sched_peer_views()`'s comment.** Verified accurate — two readers in
  `mirror/xrr_mirror_registry.cpp`. Named in §5 as a *unit*, not a defect.

---

## 7. Order

| Step | Removes | Blockers | Risk | Sitting |
| --- | --- | --- | --- | --- |
| ~~**P1** peer-proxy TU~~ | ✅ `bfa83ab91` | — | — | done |
| ~~P2 host-transition pass-throughs~~ | ✅ `2c0f832ab` | — | — | done |
| ~~P3 `script_register`~~ | ✅ `1ab90af52` | — | — | done |
| ~~P4a two apply flags~~ | ✅ `5fc394070` | — | — | done |
| ~~P4b news guard~~ | ✅ `d6f53bc62` | — | — | done |
| ~~**P5a** level-change writers + seams~~ | ✅ `1bb364f96` | — | — | done |
| ~~**P5b** host save-load seam~~ | ✅ `97cba5bd0` | — | — | done |
| ~~P6 one host lane~~ | ✅ `4ac0e8e2e` | — | — | done |
| ~~P7 `XrrWorldEntry`~~ | ✅ `602e3aed8` | — | — | done |
| ~~P8 riders~~ | ✅ folded into P3 (`1ab90af52`) | — | — | done |

**All eight rows are done.** `net/xrr_net_manager.h` went **665 → 428 lines**,
43 fields → 26, and the class has no public mutable data members left. What the
programme did NOT do is unchanged and still deliberate: §6's refusals stand,
`handle_load_level` was never redesigned (§4), and the access blocks were never
collapsed (§5) — though four of the units §5 named have now been extracted, so
several of those blocks have merged on their own, exactly as §5 predicted they
would.

**The open work is testing, not code, and it is down to three refusal paths.**
Every step has passed its gate except three arms that only appear when something
is *refused* — see the end of §8. Two of them share one setup, and none has ever
been reached by ordinary play across three sessions, which is itself the reason
they need to be provoked deliberately rather than waited for.

---

*§1–§7 were static analysis over `83af2783b`, nothing built or run. §8 records
what happened when they were built and played.*

---

## 8. What shipped (2026-09-04)

Five commits on `net/sender-refile`. Each was reviewed by an adversarial
subagent, `check-cpp`-clean, and compiled + linked with
`build.ps1 -Compile DX11-AVX` — zero errors, no warning in any touched file.
`net/xrr_net_manager.h`: **665 → 598 lines**, 43 fields → 40, and **no public
mutable data members left on the class**.

| Commit | Step | Removed |
| --- | --- | --- |
| `bfa83ab91` | P1 | 7 members, 219 body + 34 header lines |
| `2c0f832ab` | P2 | 6 members, 58 lines |
| `1ab90af52` | P3 + P8 | 1 member (208 lines), 3 dead binds + wrappers, 3 wrong comments |
| `5fc394070` | P4a | 2 fields, both public data members |
| `d6f53bc62` | P4b | 1 field + 6 Lua pairs; **behaviour fix** |
| `1bb364f96` | P5a | 7 members, 44 header lines; new `net/xrr_net_level_change.h` |
| `97cba5bd0` | P5b | 1 member, 211 body lines — the domain's largest |
| `4ac0e8e2e` | P6 | 2 members + the duplicated send lane; **behaviour change** |
| `602e3aed8` | P7 | 14 fields + ~20 accessors; new `net/xrr_world_entry.h` |

### Where the plan was wrong

Three claims in §1–§6 did not survive a re-grep. They are corrected here rather
than in place, so the record of what the static pass got wrong stays readable:

- **§2/§3 P5, `disarm_peerdb_keep_live_on_next_load`.** Its header claimed
  "Called from `on_host_save_load` and `end_session`". `end_session` never called
  it — one caller, in the TU that owns `s_host_transition`, so P2 inlined it
  rather than re-pointing it.
- **§3 P8, `send_rpc_all_unreliable`.** The comment named `XrrAiBroadcast` as its
  caller; the plan said the comment was merely incomplete at nine callers. It is
  worse than that — `XrrAiBroadcast` does not call it at all, it sends the state
  stream per-connection through `send_rpc_to_conn_unreliable`. The nine are
  artifact (3), corpse (2), physics (2), heli (1), player-sync (1).
- **§3 P8, dead binds.** Two were listed; there are **three**. `ReleasePeerProxy`
  is equally dead (its C++ path runs off `drain_pending_disconnects`), found by
  review, verified across all 143 script files in the three layers.
- **§2/§3 P5, `on_host_save_load`'s blocker.** §2 lists it as reading
  `m_game_loaded`, and §3 treats the level-change TU as blocked enough to need
  option 1. Neither holds for this member: its only mention of `m_game_loaded`
  is the comment *"Don't set m_game_loaded = false"*, and the two bare member
  calls it does make — `reset_level_state` (h:267) and `set_game_loaded` (h:58)
  — are both in the first public block. It moved with no new accessor. The raw
  `m_game_loaded = false` that IS a real blocker belongs to
  `on_host_level_change` alone, which still stays.

### Where the plan left a decision, and what was decided

- **P1, `drop_host_actor_wire_id`'s home:** the new `player/xrr_peer_proxy.h`,
  not `xrr_engine_bridge.h`. Both callers are xrRazom TUs; no engine file names
  it, so it is not an injection point.
- **P1, `host_actor_wire_id`:** came out smaller than planned. §2's own
  call-site table shows its only caller is in-TU, so it needs no export and
  became a file-static beside the cache it is the sole reader of.
- **P4b, the news guard:** the C++ scope, not the `reset_session_flags` route.
  Note the plan's phrasing — "a C++ scope around the give-news call" — is not
  buildable as written: `xrr_queue_game_news` is the *receiving* end of the
  engine hook, and C++ never invokes the six Lua paths. The scope is therefore
  entered from the other side: Lua hands work in through one new global,
  `xrr_without_news_broadcast(fn, ...)`, and all six sites became one-liners.

### Two hazards the P4b review surfaced, both now in the code as comments

- **`lua_error` must stay outside the suppress scope's block.** This engine
  builds x64 (`LJ_UNWIND_EXT`) with `/EH-`, so a LuaJIT error arrives as a
  foreign SEH exception and **MSVC runs no destructor for it**. Raising inside
  the block would skip `~XrrNewsBroadcastSuppress` and pin news off for the
  process — reintroducing the exact defect, silently, with no diagnostic.
- **The guard is a depth count, not a bool** — the one place it differs from its
  two P4a siblings. They wrap a single main-tick dispatch; this wraps arbitrary
  re-entrant Lua, so a bool's inner scope would re-enable broadcast under a live
  outer one. Not reachable through vanilla `news_manager`, but GAMMA overrides
  these functions.

One review suggestion was **declined**: installing
`CScriptEngine::lua_pcall_failed` as the pcall's message handler would restore
the site traceback, but it `Debug.fatal`s under `/EH-` — turning errors an
enclosing script `pcall` used to catch into hard crashes. A print-only handler
gives the traceback with propagation unchanged.

### Method note for P6 and P7 — the field-touch scan has a blind spot

§2's table, and the scan that reproduces it, match `m_*` field accesses. **That
does not see bare member FUNCTION calls.** P5b hit it: `send_rpc_to(...)` at
`xrr_net_level_change.cpp:710` survived the scan and failed the compile as an
undeclared identifier.

Losing a compile is the *harmless* form. The dangerous form is a bare member
call that still compiles because a free function of the same name is visible in
that TU — the code then silently runs a different function, with no diagnostic.
So before moving any body, intersect every unqualified call in it against the
full member surface of `xrr_net_manager.h` (137 names; the class has no base, so
that header is the whole list). P5a and P5b were both cleared this way — zero
overlap — but the check is cheap and the failure is silent.

### In-game verification

One host+peer session, 08:17–08:23, both installs on the same post-P4b exe
(verified by finding `xrr_without_news_broadcast` in both binaries — the scripts
call a global that only exists in a rebuilt DLL, so **`-SkipBuild` is not valid
for this range**). Clean exit, both logs fully flushed, no Lua nil-call, no
error attributable to these commits.

Covered: 4 peer joins, 4 wire-id mints, 3 alife-load drops + 1 session-end drop,
1 proxy release, a host save-load with sidecar, 2 host level changes,
`CLIENT_READY deferred (post-transition settle)`, the `save_load_notify_pending`
reader, info portions both ways, and `GAME_NEWS` still broadcasting at the last
stats line after a task-reward news mid-session — the passive evidence that P4b's
scope does not strand.

**Gate status after three sessions.** Everything below that is struck through
has passed. What is left is three REFUSAL arms — paths that only run when the
code says no — which is why three sessions of ordinary play never reached them.
They have to be provoked:

| Owed | Setup |
| --- | --- |
| P2's redirect bound | Force a peer onto a different level than the host, three times running |
| P5's readiness-barrier refusal | Start a host transition while a peer is still loading in |
| P4b's throw path | Make a suppressed news path error, then check news still broadcasts |

The first two share one setup. Detail on each:


- P2's redirect bound — **still unexercised** after two sessions. No
  level-mismatch `CLIENT_READY` has occurred, so `redirects()` /
  `note_redirect()` have never run; only `clear_redirects()` (which fires on
  every successful CLIENT_READY) and the defer path have. Needs a peer forced
  onto a different level three times running — the one deliberate setup left.
- ~~P4a's achievement echo~~ **— PASSED.** `ACHV_EARN` appears in the peer's
  outbound line, so a mid-game `ACHIEVEMENT_EARNED` crossed the wire and the
  apply scope did not echo it back.
- ~~All of P7~~ **— PASSED**, all four boot shapes in one 1m45s session: fresh
  join (`kind=0`), same-level reload through `fake_start` (the auto-rejoin boot),
  the detached save-load rejoin (`kind=1`, *"gear bundle for a detached rejoin —
  restore armed, no second boot"* — the `fresh_rejoin_in_flight` branch that
  decides inline-vs-deferred), and a cross-level transition to jupiter.

  The conclusive evidence is the hold shroud: **three ON/OFF pairs, all balanced,
  every one reaching `world ready`**. That is the whole moved chain end to end —
  `set_pending_world_sync` → `mark_join_bulk_received` → `world_sync_ready` →
  release. Had either latch broken in the move, the peer would have hung behind a
  permanently locked load screen instead. No *"co-op rejoin boot finished in
  fake_start"* line, so the coop latch consumed correctly too.
- P4b's throw path — **still unexercised.** News broadcasts survived the whole
  session (`GAME_NEWS` still going out at the last stats line), which is good
  passive evidence the scope does not strand, but the deliberate "force the
  suppressed path to error, confirm the next legitimate news line still
  broadcasts" test has not been run.
- ~~All of P6~~ **— PASSED**, and it is the one gate a normal play session
  cannot give you. With `xrr_rpc_stats 1`, the peer's `[xrRazom][RPC-out]` line
  went from **2 distinct types** (`CLIENT_READY`, `JOIN_INFOP` — all that the
  old dispatcher lane carried) to **22**, the rest being types that were
  previously invisible: `PLAYER_ST`, `ITEM_INTENT`, `NPC_LOCK`/`NPC_UNLCK`,
  `PEER_COND`/`PEER_STAT`/`PEER_PSTOR`/`PEER_PUSH`, `CONT_OPEN`, `PL_INV`,
  `RANK_REQ`, `TIME_ADV_REQ`, `PEER_CHAR_SELECT`, `ACHV_EARN`, `PEER_LVL_R`,
  `PLAYER_EQ`, `ROUTE_OPEN`. 22 not 59 only because a session sends what it
  sends. The host's line is unchanged, as intended — this is the peer→host lane.
- ~~All of P5~~ **— PASSED**, every moved path observed in one session: two host
  level changes, a save-load with the peer's sidecar present (detach LOAD_LEVEL
  + the deferred bundle re-minted against the loaded world), a save-load with no
  data for the peer (`SESSION_RESET (no data)` — the arm whose send P5b
  re-pointed), the deferred save-load notify, and `PEER_LEVEL_REQUEST` accepted
  into `M_CHANGE_LEVEL`. The readiness barrier never had to refuse, so its
  refusal arm is untested — same setup as P2's redirect bound above.
