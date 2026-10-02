# PDA news broadcast: share by origin, local by default

**Status:** design + GAMMA audit, 2026-09-27; revised 2026-09-28 for the merged
host-authoritative restrictors (PR 83). Implemented 2026-09-28, not yet verified
in-game (§8). Class: general gap.

## 1. Problem

Every `give_game_news` on the host is queued for all peers
(`script_game_object_inventory_owner.cpp:139` → `xrr_queue_game_news`,
`xrr_rpc_world.cpp:96`). The only exit is an opt-out scope,
`xrr_without_news_broadcast`, applied by hand at six sites; two more sites opt out by
other means (`send_tip = NOOP` in `xrr_patch_wpo`, `without_dialog_sham` in
`xrr_patch_quests`). Peers never broadcast.

Opt-out is the wrong default for a 577-mod pack: every mod that tips the host about
its own inventory, hotkeys, crafting or stats pollutes every peer, and every system
both machines run (task `on_fail` effects, info-gated scans, surge warnings) doubles
the line.
Each fix is one more per-site wrap.

The `type` byte cannot tell them apart: `news_manager.send_tip`,
`dynamic_news_helper.send_tip` and DNM all pass 0.

## 2. Audit (GAMMA profile, winning copy of each script)

348 raw grep hits across 111 files (58 mods + base + modded-exes gamedata); 291 real
call sites after removing funnel definitions, comments and dead code. One question
per site: *does the peer's own copy fire this line for its own player?*

| Verdict | Sites | Meaning | Broadcast today is |
| --- | --- | --- | --- |
| LOCAL | 174 | the host player's own action/state | pollution |
| DUP | 25 | the peer fires the same line itself | a doubled line |
| SHARED | 51 | a host-only system; the peer can't produce it | correct |
| UNSURE | 40 | see §6 | — |

(Agent verdicts, with two corrections from xrRazom's own patches: `tasks_defense` 8
DUP → SHARED and the bar arena 16 UNSURE → SHARED, per §4. Since PR 83 the ~30
restrictor story-radio sites once UNSURE are SHARED too — §4. Task status-functor
narration was filed DUP and is SHARED: the peer never runs a status functor — §4.)

Raw per-site tables (session scratch, not committed): `batch1..5_result.md`.

The SHARED set is small and has one shape: **the line originates in logic that runs
on the host only.** NPC schemes (mirror gate), replicated restrictors' condlist
effects (PR 83), DNM (silenced on the peer by `xrr_patch_client.script:479`), and mod
systems xrRazom already switches off in an `apply_peer` (`tasks_defense`, RF
packages). The broadcast should follow authority, not be subtracted from everything.

## 3. Model

> Host news stays on the host. A line is broadcast only when it is raised inside a
> share scope, or some Lua frame on the stack belongs to a declared **shared
> origin** — unless a funnel rule says each machine shows its own.

Precedence, checked in `xrr_queue_game_news` behind a new `has_active_peers()` gate
(today it gates on `is_session_active` only):

1. **Suppress scope** (existing `XrrNewsBroadcastSuppress` depth) → local. Kept for
   the two *funnel* rules, which hold regardless of origin: `send_task`
   (`xrr_patch_quests.script:1552`) and `relocate_item`/`relocate_money`
   (`xrr_patch_common.script:118`). A declared origin like `tasks_defense` calls
   `give_task`/rewards; without these, its task and reward pops would double.
2. **Share scope** (new, same counter shape) → broadcast.
   `xrr_with_news_broadcast(fn, ...)`, the inverse of the existing helper.
3. **Declared origin on the stack** → broadcast.
4. Otherwise local.

- **Scope or stack walk:** where xrRazom already computes authority, it opens the
  share scope itself (its own host-only handlers, replicated restrictors — §4). The
  stack walk is only for third-party origins whose entry points cannot be wrapped:
  registered callbacks hold the function value, so a `module.fn` swap misses them.
- **Mechanism:** walk the script engine's Lua stack (`lua_getstack` /
  `lua_getinfo("S")`, as `script_storage.cpp:610` already does). The chunk name is
  `@` + the full path given to `do_file` (`script_engine.cpp:530` →
  `script_storage.cpp:1005`), so a frame's script is the lowercased basename of
  `source` without the extension (namespaces are lowercased). A frame matches a
  declared script, or a declared function by `(source, linedefined)`.
- **Declarations:** `xrr_share_news_from("dynamic_news_manager")` (whole script) or
  `xrr_share_news_from(dialogs_agr_u.send_news_agr_u_bandit_boss_on_going)` (one
  function, identity captured via `lua_getinfo(">S")`). Made in the host/common
  install path of the patch file that makes the system host-owned — the walk runs on
  the host. The set is cleared per game start (the VM rebuilds).
- **Two stack constraints.** A function declaration misses news raised from a
  `CreateTimeEvent` closure created inside it (the closure, not the function, is on
  the stack) and from a `return funnel(...)` tail call (LuaJIT elides the frame). A
  whole-script declaration survives both; xrRazom's own timer-deferred lines use the
  share scope. None of the functions in §4 tail-calls its funnel (checked).
- **Timers inherit the share scope:** on the host, a `CreateTimeEvent` armed while a
  share scope is open (and no suppress scope inside it) fires inside one
  (`xrr_patch_common.script`, `patch_time_events_inherit_news_share`). The stored
  callback becomes `xrr_with_news_broadcast` with the real one as its first argument:
  no closure, and a taken slot allocates nothing. Declared origins do not propagate.
- **Declare the origin, never a funnel.** `dynamic_news_manager_patch_dmg.script`
  (425) owns `dynamic_news_helper.send_tip` and `descriptive_stash_coordinates.script`
  (295) owns `news_manager.send_treasure`; both sit on the stack of personal and world
  lines alike.
- **Fails safe, per line:** a coroutine origin does not show its own frames on the
  main-state stack → local. A misclassified site costs its line on the peer, never
  pollution. That holds only because every whole host-only *class* is declared up
  front (§4); an undeclared class loses all its lines.
- **Cost:** host with peers only, once per news line, C API only — no Lua allocation.
- **Sound pairing:** `xrr_set_news_sound` attaches the pending actor sound to the
  first line flushed that tick. The sound call is classified like a line (same
  scopes, same stack walk) and dropped when local, so a local line's sound never
  pairs with a shared line queued in the same tick, whichever order they arrive in.
- **Deleted:** the four per-site `xrr_without_news_broadcast` wraps guarding lines
  that are local under the new default — `send_tip_local` (`xrr_net_client.script:10`),
  `money_tip` (`xrr_patch_inventory.script:74`), `xrr_achievement_sync.script:57`,
  `xrr_patch_pda.script:614`. The WPO `send_tip` swap stays: it is about the identity
  swap, not the broadcast.
- **Unchanged:** the `GAME_NEWS` payload and the i18n decompile. No proto bump.

## 4. Initial shared origins

| Origin | Why host-only | Sites |
| --- | --- | --- |
| Replicated restrictors, share scope: the host runs a restrictor's condlist pick under `xrr_with_news_broadcast` when `relayed_restrictor(npc)` holds (`xrr_patch_restrictor_logic.script:532`; flag set by the pick wrap, `xrr_patch_quest_story_effects.script:189`). Not a `bind_restrictor` declaration: scheme-internal calls run on every machine (`:530`) and would double | the peer never evaluates a replicated restrictor (PR 83, `xrr_patch_restrictor_logic.script:334-364`, `sr_timer` gate `:399`) | ~30 story radio (`xr_effects` LTTZ/Saharov, `gen_stitch_message`, `yanov_invitation*`, `pripyat_*_message*`, `dialogs_lostzone` ISG) + the 16 `bar_arena_*` tips |
| `dynamic_news_manager` (script) | peer silenced, `xrr_patch_client.script:479` — **extended** with `GossipTaskDRX` (reached from DNM's own `actor_on_update`, `:108`) and `RadioInHeli` (`axr_radio_in_heli`). `GossipTaskRepeatTimeout` has no caller in GAMMA and is left alone | 8 direct; also covers `axr_trade_manager` / `aaaa_script_fixes_mp` trade jobs, `xr_gather_items`, `xrs_kill_wounded` (they call DNM methods) |
| `xr_remark`, `mob_remark`, `sim_offline_combat` (scripts) | NPC scheme / offline sim | 3 |
| `sound_theme.npc_sound:play` (function; `actor_sound`/`object_sound` stay local) | NPC scheme voice lines; `closecaption` radio rides under it | 2 + captions |
| `tasks_defense`, `z_barrier_defense_emission_fix` (scripts) | peer seeds empty state and NOPs `actor_on_first_update`, `xrr_patch_client.script:363` | 11 |
| `dialogs_agr_u.send_news_agr_u_bandit_boss_on_going` (function) | NPC-to-NPC radio over `db.OnlineStalkers` | 2 |
| RF packages `tb_radio_thing`, `failsafepackagespawn`, `checkrelationchange`, `remindaboutpackage` (functions; time-event callbacks or called by name, so on the stack) | the peer NOPs all four and relies on the broadcast, `xrr_patch_rf_packages.script:105-116` | 4 |
| Task status functors, share scope: the host runs `check_task` under `xrr_with_news_broadcast` (`xrr_patch_quests.script`); the functor's timers inherit it (§3), which covers `nta_utils.delayed_message*`. `send_task` stays local by its suppress scope; `on_complete`/`on_fail` run from `task_callback`, outside the scope, on each machine | the peer runs `check_task` with `status_functor` nil | New Tasks narration (`tasks_the_living_fire`, `tasks_skyfall`, `tasks_no_step_back`, `tasks_hold_the_ground`, …), `tasks_pump_station_defense` radio |
| xrRazom, share scope: `deferred_tip` join/leave tips (`xrr_net_server.script:16`), `xrr_on_stash_cleaned`'s `send_treasure` (`:305`), `xrr_patch_nta` party trigger (`:179`, `:190`) | host-only handlers whose text is meant for the party | — |

Restrictor effects the host runs *for its own actor* and relays for the peer to
replay (GATED/ALWAYS/MOVES in `xrr_patch_restrictor_logic.script`'s `FX`) raise no
news in vanilla. A mod effect registered through `register_effect` that does must run
under the suppress scope on the host, or the host's broadcast and the peer's replay
double it.

`xrr_net_server` gets scopes, not a whole-file declaration: its box-open and
disassembly handlers run under the identity swap and must stay local.

## 5. What the flip fixes without further work

- **Pollution:** all 174 LOCAL sites (inventory, repair, crafting, hotkeys, stat
  tips, personal dialog rewards).
- **Doubles:** `operacia_monolith` info-gated scans; New Tasks fail tips
  (`=*_fail_message()` in `on_fail`, run by each machine's `task_callback`);
  `game_statistics` achievement tip (re-delivered by
  `xrr_achievement_sync`); `txr_routes` route-opened message (peer re-fires via
  `OnRouteOpened`). (Emission and psi-storm warnings are not PDA news; the one
  surge tip, "surge while asleep" at `end_surge`, is per-machine and stays local.)
- **xrRazom's own:** `xrr_wounded.on_peer_wounded/recovered` — every machine already
  gets its own notify; the host's copy today reaches the downed peer as a tip about
  itself.

## 6. Open (UNSURE) — decide or test

1. `game_relations.send_news` (ceasefire on task `on_complete`) — are faction
   relations one world state here? If yes, shared.
2. `xr_eat_medkit.broadcast` — NPC action scheme; likely shared like `xr_remark`.
3. `sound_theme` actor/object sounds (`:495`, `:701`), `tasks_guide` escort squad
   death, `tasks_mystery_of_the_swamps` — trigger authority unclear.
4. Generic wrappers (`_g_patches.print_tip`, `utils_catspaw_common.dotip`,
   `dph_debug_log`) — verdict belongs to their callers; the stack walk handles them.

## 7. Found in passing — separate fixes

- **176 Encyclopedia Messages Restored:** replaces `unlock_note` / `unlock_article`
  with direct `give_game_news`, so `xrr_patch_encyclopedia`'s mute (which patches
  `actor_menu.set_notification`) never applies. Peer-local, unaffected by this plan: a
  joining peer gets one popup per unlocked entry from `OnEncyclopediaBulk`. Patched
  separately: `xrr_patch_encyclopedia_messages_restored.script`.
- `xr_remark.script:134` calls `news_manager.send_tip_nosound`, which does not exist
  in base — vanilla bug, not ours.

Docs to update with the implementation: `docs/guides/lua_api.md:659` (the helper pair);
`docs/gamma/SUPPORT_STATUS.md:411` (116 Dialogues Expanded — "each player reads their
own news feed" is wrong: DNM is host-only); `xrr_host_authoritative_restrictors.md`
§5 news row ("Already broadcast") → point at §4 here.

## 8. In-game gates (host + 1 peer, GAMMA)

1. Host repairs / crafts / uses a hotkey tip → nothing on the peer.
2. DNM chatter and an NPC kill report → on the peer, once.
3. Host completes an achievement → the peer sees it once (from `xrr_achievement_sync`).
4. Host takes a task with a reward from a `tasks_defense` mission → the peer sees no
   "New mission" / reward pop for the host's task.
5. Peer joins / leaves → host and a second peer see the join tips.
6. Peer goes down → no "X is down" on the downed peer itself.
7. Bar arena fight → the peer gets the round tips, once. Depends on PR 83's three
   unbuilt review commits (arena all-players gate): a failure here may be theirs.
8. A replicated restrictor's story radio (e.g. a Saharov/LTTZ zone line) → on the
   peer, once, whichever player trips it.
9. The Living Fire's stage narration (delayed NPC/actor lines) → on the peer, once;
   failing a New Tasks mission → one fail tip per machine.
