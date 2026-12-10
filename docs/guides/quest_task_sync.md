# Quest and task sync: one journal, the host decides

This guide describes how quests reach every player in a co-op session: how a peer is offered a task,
accepts it, sees its text and marker, makes progress on it and gets paid for it. It also covers the
neighbours that share the same machinery: dialog actions a peer hands to the host, info portions, PDA
news, achievements, the actor pstor and the Bar arena.

Where a design doc already describes one part in detail, this guide gives the rule and links to it:

| Design | What it holds |
|---|---|
| [xrr_host_authoritative_ph_logic.md](../designs/world/xrr_host_authoritative_ph_logic.md) | Proposed: host-authoritative physics-object logic, the remainder of the restrictor work (built model: [restrictors and doors](world_sync_objects.md#restrictors-and-doors)) |

Engine and vanilla facts this guide relies on are in [docs/engine/](../engine/); it links to them
instead of repeating them. Lua paths are under `xrRazom/gamedata/scripts/`, C++ paths under
`src/xrGame/xrRazom/`.

## Contents

- [The model](#the-model)
- [Messages](#messages)
- [A task's life](#a-tasks-life)
- [What a peer never runs](#what-a-peer-never-runs)
- [Task text](#task-text)
- [Targets and shadows](#targets-and-shadows)
- [Local tasks](#local-tasks)
- [The silent restore](#the-silent-restore)
- [Team progress on the host](#team-progress-on-the-host)
- [Rewards](#rewards)
- [Dialog actions the host runs](#dialog-actions-the-host-runs)
- [Info portions](#info-portions)
- [PDA news](#pda-news)
- [Achievements](#achievements)
- [The actor pstor](#the-actor-pstor)
- [The Bar arena](#the-bar-arena)
- [Log lines that prove it](#log-lines-that-prove-it)
- [Decisions that stand](#decisions-that-stand)
- [Known gaps](#known-gaps)

## The model

**One shared journal, owned by the host.** Every player has the same tasks. The host's
`task_manager` is the authority: it gives tasks, advances their stages, picks their targets and
decides when they complete or fail. Each peer holds a copy of every host task in its own
`task_manager`, so the vanilla PDA, map spots and dialogs work on the peer unchanged.

**Any player's actions count.** An item a peer carries counts towards a task, a peer standing at the
barrier arms the barrier defense, and a peer can hand a task in. The host does the counting
([team progress](#team-progress-on-the-host)).

**Every player is paid.** A completed task pays the host through vanilla and each peer through
`QUEST_REWARD` ([rewards](#rewards)).

**The peer never decides.** A peer does not run a task's setup, its status functor, its condlists or
its reward. Each of these reads state that exists only on the host: the host's A-Life, its actor
pstor, the NPC the host thinks is talking. A peer that ran them would fork the journal. The peer
renders what the host sends, and sends its own actions (accept, skip, hand-in, a dialog action) up
for the host to run.

**Solo play is vanilla; a host with zero peers is not.** Every wrap checks a session predicate first.
`XrrHosting` is the listen socket, and an auto-hosting player is listening
([lua-script-env.md](../engine/lua-script-env.md#engine-lifecycle-points-seen-from-lua)). So every
`XrrHosting` wrap (`xrr_wrap_host`, `xrr_core.script`) also runs on a host with no peers, and must be
correct there.

## Messages

| Message | Direction | Carries | Handler |
|---|---|---|---|
| `JOIN_TASK_BULK` | host → joiner, Phase A | Per task: id, giver, stage, marker anchor + shadow placement, the host's title and descr | `OnJoinTask` |
| `TASK_UPDATE` | host → all | The same fields as one bulk entry, plus the task's pstor family (`pstor[tid]`, `<tid>_fetch`, `<tid>_fetch_count`) | `OnPlayerTask` |
| `FORCED_TASK` | peer → host, host → all, including a peer that holds a world but is not Ready yet (reach `WORLD`: a joiner from its rows cut, a reloader, a peer in a level transition) | A verdict: 1 fail, 2 complete, 3 cancelled | `OnForcedTaskState` |
| `TASK_ENEMY_SPOT` | host → all | The assault task's "Unknown enemy" squad spot, show / hide, 5 s keepalive | `OnTaskEnemySpot` |
| `QUEST_LIST_REQUEST` → `_RESPONSE` | peer → host → that peer | An NPC's available and ongoing tasks, their vars and offer previews | `OnQuestListRequest` / `OnQuestListResponse` |
| `QUEST_ACCEPT` | peer → host | A task id, or a pseudo-id for a [delegated action](#dialog-actions-the-host-runs), + the NPC + the peer's fetch pick | `OnQuestAccept` |
| `QUEST_SKIP` | peer → host | "Have anything else?" on an NPC | `OnQuestSkip` |
| `QUEST_REWARD` | host → all, a peer that holds a world but is not Ready yet included (reach `WORLD`) | Money + an items blob of sections and `@effect:args` relayed calls; parked on the peer until its world's progress restore | `OnQuestReward` |
| `JOIN_ACHIEVEMENTS` / `ACHIEVEMENT_EARNED` | host → joiner / any ↔ any | Achievement names | [achievements](#achievements) |
| `JOIN_INFO_PORTIONS` / `INFO_PORTION_DISABLE` | any ↔ any | Actor info-portion gives and disables. Live gives reuse `JOIN_INFO_PORTIONS`; there is no separate give message | [info portions](#info-portions) |
| `JOIN_ACTOR_PSTOR`, `PEER_PSTOR` | host → joiner / both ways | The essentials, the peer's own pstor | [the actor pstor](#the-actor-pstor) |
| `GAME_NEWS` | host → all | A shared PDA news line, rebuilt in the peer's locale | [PDA news](#pda-news) |

Multifetch lists have no task message: they ride the world m_data mirror (`WORLD_MDATA`,
[multifetch lists](#multifetch-lists)).

The task writers are in `net/xrr_rpc_pda.cpp` (`xrr_pda_send_*`), the join bulk in
`sync/xrr_join_sync.cpp` (`XrrJoinSync::tasks`). The Lua handlers are in `xrr_net_client.script`
(tasks) and `xrr_patch_quests.script` (quests).

The join bulk has no pstor family. A joiner gets its task vars from `JOIN_ACTOR_PSTOR`, which the
host sends with `WORLD_CREATE`, before the peer's world boots. `TASK_UPDATE` carries the family
afterwards, because the vars change while the task runs.

## A task's life

### Offer

1. **Peer:** the dialog window opens on an NPC the peer has locked. `xrr_on_talk_dialog_opened`
   (`sync/xrr_npc_lock.cpp`, called from `CUITalkWnd::InitTalkDialog` where the "Dialog" GUI
   registers) sends `QUEST_LIST_REQUEST` with the NPC's host id (`xrr_pending_npc_lock_host_id`).
2. **Host:** `OnQuestListRequest` opens the [peer-dialog window](#the-host-is-not-talking) and runs
   vanilla `generate_available_tasks` and `generate_ongoing_tasks` for that NPC.
3. **Host:** for each available task, `capture_offer_message` renders its offer preview and
   `collect_task_variables` gathers its vars.
4. **Host:** `xrr_quest_serialize.serialize_quest_data` packs four sections (available, ongoing,
   vars, previews), separated by `\3` because preview text may contain `|`.
5. **Peer:** `OnQuestListResponse` stores the lists in `axr_task_manager.available_tasks`, keeps a copy
   in `_G.xrr_quest_avail_full` (the working list drains as the player skips), applies the vars and
   stores the previews in `_G.xrr_task_offer_msgs`.
6. **Peer:** `dialogs.text_npc_has_task` and its siblings answer from those lists.
   `generate_available_tasks` on the peer only filters the host's list against tasks it already holds.

**Off the dialog.** A peer can ask without opening a dialog: `xrr_request_task_availability(ids,
on_complete)` (`xrr_patch_quests.script`) sends one `QUEST_LIST_REQUEST` per NPC id and calls
`on_complete` once every id is answered or after `AVAIL_REQ_TIMEOUT` (5 s); the host sends no reply for
an id `level.object_by_id` cannot resolve or when the generation throws (`OnQuestListRequest`). A second
call while a batch is in flight returns false; it is not queued. Progress is counted at the end of
`OnQuestListResponse` itself (`avail_req_note_answer`, also on the host, where the list is not
stored); session cleanup drops the batch (`xrr_register_cleanup` in `apply()`). The PDA
taskboard uses it ([pda_taskboard.md](../gamma/mods/pda_taskboard.md)).

**Host `is_sim`.** `OnQuestListRequest` takes `is_sim` from `_G.xrr_task_sim_overrides[section]`
(empty by default, filled by mod patches) or the `sim_` / `simulation_` name rule.

**Shared peer text helpers.** `xrr_peer_task_offer_preview` (host capture, `UnpackI18nText` applied),
`xrr_peer_task_long_description` (`task_manager.task_ini` `fetch_descr` + the synced `<tid>_fetch`, else
`job_descr`) and `xrr_peer_render_fetch_preview` are exported; the dialog's `peer_task_text` and the
taskboard both call them.

**Offer previews.** The iconed line under a job ("Location: …", a bounty's portrait, a fetch's
"needs: …") comes from vanilla `give_talk_message2`, which a task's `on_job_descr` calls from a
`CreateTimeEvent`. The engine draws it only while a local talk menu is open, and the peer cannot run
`on_job_descr` (it rolls the target). So the host renders it and the peer replays it:

1. `capture_offer_message` replaces `_G.CreateTimeEvent` so that the deferred closure runs at once.
   It must be `_G.`: task modules call the bare global name
   ([lua-script-env.md](../engine/lua-script-env.md#modules-namespaces-and-globals)).
2. While the closure runs, `db.actor` is a proxy table. Its `give_talk_message2` records caption,
   text, icon and template; every other field forwards to the real actor. The outer effect (the
   target pick, `save_var`) runs against the real actor.
3. The caption and text are packed with `PackI18nText`, so the peer renders them in its own locale.
4. The peer's `peer_task_text` replays the preview one frame later, when the talk menu is settled.

Fetch previews are the exception. The capture stops before `trigger_fetch_func`, which only does the
host-side fetch setup. The peer renders the fetch line itself (`xrr_peer_render_fetch_preview`),
from the host's `<tid>_fetch`, so the count reflects the peer's own inventory. Without that var the
peer skips the line rather than roll its own item.

The capture misses a task that calls `give_talk_message2` synchronously, outside a time event. A
throw inside the deferred closure is swallowed by its own `pcall` and leaves no preview;
`capture_offer_message ERROR` is logged only for a throw in the outer condlist or in
`trigger_fetch_func`.

### Accept

1. **Peer:** the dialog calls `task_manager:give_task`. The wrapper runs vanilla locally, then sends
   `QUEST_ACCEPT` with the giver taken from the dialog lock (`xrr_pending_npc_lock_host_id`) first — on
   the dialog path `task_giver_id` is usually a squad id. With no lock held it falls back to
   `task_giver_id` when that is a number in (0, 65535) that `level.object_by_id` resolves (the `type()`
   test matters: a non-number giver from another mod would throw after the local give already ran);
   otherwise it logs `give_task PEER id=… no lock host_id, not sent`. If the peer rolled a fetch item,
   the same message also carries its section and count (`SendQuestAcceptFetch`).
2. **Host:** `OnQuestAccept` seeds `<tid>_fetch` from the peer's pick, stamps the wait clock of a
   `check_if_enough_time_passed` task (the dialog's `save_ctime` ran only on the peer), opens the
   peer-dialog window and calls `give_task` inside a `pcall`.
3. **Host:** vanilla runs `on_init`. Then `broadcast_task` sends `TASK_UPDATE`.
4. **Peer:** `OnPlayerTask` stores the target and text, and gives the task if it does not hold it yet
   (`apply_remote_task`, with `_G.xrr_applying_remote_task` set so the give does not send another
   accept).

**The peer is the authority for the fetch item.** `setup_fetch_task` picks a random item, and the
peer picks first, in its dialog. The host adopts it: `wrap_fetch_setup` returns early when
`<tid>_fetch` already holds a valid section. A task the host takes itself rolls on the host, and the
peer gets the item through the task's pstor family.

**A throw in `on_init` loses the task.** Vanilla gives in three steps:
1. `CRandomTask:give_task` stores `task_info[id]`;
2. `CGeneralTask:give_task` runs `on_init`;
3. only then `db.actor:give_task` adds the journal entry and the PDA notice.

A throw in step 2 is caught by the accept's `pcall` (the host logs `OnQuestAccept give_task ERROR`),
but the entry from step 1 stays. Every later give of that id is skipped as a duplicate
(`give_task SKIP duplicate`), so the task never appears.

### While it runs

**Host:** the `check_task` wrap broadcasts the task again on a stage, target or giver change, and when
the target drifts ([targets](#targets-and-shadows)). The giver can change outside `check_task`:
`axr_task_manager` hands a dead giver's task to his squad commander. After the original runs, the wrap
returns when `self.t` is nil: a finished repeat-timeout record (stage 255) keeps its stale
`current_target`, and the drift path would otherwise re-give the dead task to peers.

**Peer:** `OnPlayerTask` applies the stage and giver. On a stage advance it pops "Mission updated"
itself; a same-stage update is muted ([the silent restore](#the-silent-restore)).

### Completion

1. **Host:** the status functor or a hand-in reaches `complete`, and the engine fires `task_callback`,
   which sends `FORCED_TASK` (2).
2. **Host:** `task_callback` replays `on_complete` inside a `pcall`, so a throwing effect cannot cost
   the peers their reward. While it runs, `_G.xrr_completing_task_id` is set.
3. **Host:** the items the task consumed are taken from the party, then `QUEST_REWARD` is sent
   ([rewards](#rewards)).
4. **Peer:** `OnForcedTaskState` sets `forced_status` and clears `on_complete`, so the engine's own
   completion runs without the host-only effects. The peer's `task_callback` runs with
   `_G.xrr_host_driven_task_effect` set ([DRX](#drx-questlines)).

A peer hand-in goes up:
1. **Peer:** `set_task_completed` sends `FORCED_TASK` to the host and clears the local `on_complete`.
2. **Host:** `OnForcedTaskState` sets `forced_status` and fans the verdict out at once.
3. **Host:** when vanilla consumes `forced_status`, `task_callback` sends the verdict again.

Every handler is idempotent, so the duplicate is harmless.

Fail and cancel take the same path: `set_task_failed` sends 1, `set_task_cancelled` sends 3
(`cancelled_by_actor`, for the `on_cancel` condlist and the stat). All three
(`relay_forced_state`) wrap the installed originals, so another mod's wraps of them (RPG-XP-Redux)
run again †.

## What a peer never runs

| What | Where it is cut | Why |
|---|---|---|
| `on_init` | `CGeneralTask:give_task` wrap: `self.on_init = nil` on a client | The host runs it on every give, a peer's accept included; its effects replicate. On a peer it re-ran effects against host-only state (an NTA stash task read a stash id only the host had rolled) |
| The status functor and condlists | `CGeneralTask:check_task` wrap on a client. A [local task](#local-tasks) keeps its condlists, never its status functor | A peer's own verdict could latch `fail` on a giver it holds no record of. Verdicts come only from `FORCED_TASK` |
| `give_reward` | `CGeneralTask:give_reward` returns on a client | Peers are paid by `QUEST_REWARD` |
| `on_complete` | Cleared on `FORCED_TASK` complete and on the peer's own hand-in | The host consumes the items wherever they are; a local strip would race it. This also skips vanilla's `save_var(id, nil)`, so the peer keeps `pstor[tid]` |
| Host-only functors | `HOST_ONLY` in `xrr_patch_task_guards.script`: each returns a fixed value on a peer | Setup effects, spawns and status functors that read host caches. They also cover the stash and pump-station tasks (`drx_sl_create_quest_stash`, the pump-station status functor), with the `check_task` cut, `PASS_FUNCTORS` and `wrap_task_functors`: xrRazom ships no `tasks_stash.script` or `tasks_pump_station_defense.script`, so GAMMA's own versions (Tasks QoL Pack, Quests Rebalance) apply † |
| Target and text functors | `wrap_task_functors` | Answered from the host's data ([text](#task-text), [targets](#targets-and-shadows)) |

**Why verdicts come only from `FORCED_TASK`.** Dynamic tasks carry a
`{!task_giver_alive(<tid>)} fail` condlist. A peer world holds only the host's online creatures, so a
giver off-level or out of range has no peer server object, and the condlist latched
`last_check_task = "fail"`. The peer's `task_fail` override (`xrr_patch_client.script`) refuses to
fail without `forced_status == "fail"`, so the task stayed in the PDA, but every reader of
`last_check_task` (QoL Bundle's `fetch_item_icon`, a task monitor) saw it failed. The `check_task`
wrap now nils `status_functor` and swaps `condlist` for a shared empty table (`NO_CONDLISTS`) on a
peer, restoring both afterwards; a local task keeps its condlists. A peer's `last_check_task` is set
only when vanilla `task_complete` or the peer's `task_fail` override consumes a `forced_status`. The host's `task_callback` sends
`FORCED_TASK` for every completion and failure, so a condlist verdict on the host reaches the peer one
message later.

Since the `check_task` cut, several `HOST_ONLY` entries may be reachable on a peer only through a
caller outside `check_task`, if at all; nobody has checked which. `all_attackers_dead` exists because
`MDATA[tid].attackers` is host-only: on a peer it is nil, and `pairs(nil)` is fatal. It returns
`false`, not `true`, because an empty set reads as "all dead" and would latch `+*_finished` while the
host still fights.

## Task text

The host's `current_title` and `current_descr` ride every `TASK_UPDATE` and bulk entry
(`broadcast_task` → `XrrAlife():SendGetTask`; the join bulk in `XrrJoinSync::tasks`). A peer's own
text functors would read its machine-local state and return the wrong text or nil. Both writers send
`""` for a missing value, and the peer's `stash_synced_task_text` turns `""` back into nil, so an
empty host title falls through to the peer's own functor and then the floor below, instead of
becoming an empty title.

On the peer, `wrap_task_functors` answers `title` and `descr` in this order:

1. the host's text (`xrr_get_synced_task_text`, from `_G.xrr_synced_task_text`), stashed before the
   give, because `CGeneralTask.__init` runs the text functors synchronously;
2. the local functor, inside a `pcall`;
3. the task's last known text;
4. a placeholder string (`st_xrr_task_untitled` / `st_xrr_task_no_descr`).

The floor never returns nil or false. Luabind passes both to a `const char*` as NULL, and a NULL
title becomes a null `shared_str` that crashes later
([lua-script-env.md](../engine/lua-script-env.md#luabind-binding-rules)). Vanilla's
`db.actor and functor(...)` idiom yields `false`, so false counts as missing too.

The wrap forwards extra arguments (`...`): `multifetch_task_descr_functor` takes a fifth one, and a
four-argument wrap broke the multifetch preview on both machines.

The wrap's peer branch is skipped on the host and for a [local task](#local-tasks). It tests
`XrrPeering`, false in solo, so solo play never enters it. `wrap_task_functors` wraps the `task_functor` table once
per VM, from `xrr_patch_task_guards.apply()`; an entry assigned after that is not wrapped. No patch
assigns one today: `yan_ecolog_semenov_task_target_1` runs vanilla's functor on the host, and a peer
takes the synced target †.

An entry is dropped only by `xrr_session_cleanup` or by an update that carries no text, never when
a task ends. Each give is preceded by a
fresh stash for its id, so a stale entry is never read.

**Dynamic tasks need their pstor family.** A dynamic task keeps its generated parameters in
`pstor[task_id]`, written by `on_init`, which the peer does not run. Without it the peer's title
functor (`general_fate_name`) returned an empty name. `TASK_UPDATE` carries the family, applied by
`apply_task_pstor_family` (`net/xrr_rpc_pda.cpp`) before `OnPlayerTask` gives the task, as a
field-wise merge so the peer's own fields under `pstor[task_id]` survive. An already-given task heals
itself: `CGeneralTask:check_task` re-reads the title every 500–1000 ms.

- The family is one table, `XrrPstorEssentials::TASK_KEY_SUFFIXES` (`""`, `_fetch`, `_fetch_count`, in
  `sync/xrr_pstor_essentials.h`). The essentials classifier and the rider writer
  (`write_task_pstor_family`) both read it, so they cannot drift; a new key family is one row.
- The writer sends every suffix every time, an absent key as `PSTOR_NIL`, and a count of 0 when the
  actor pstor cannot be collected.
- The reader runs each entry through `xrr_pstor_apply_host_value`: only a table value under a task id
  merges on a peer; every other value overwrites. A nil value is a no-op (`pstor_apply_actor_var`
  refuses nil), so the rider never deletes a key.

### Multifetch lists

`tasks_multifetch` keeps each multifetch task's required and optional lists in a file-local `_M`. Only
the offer setup builds it (`xr_effects.multifetch_on_job_descr`, on the host), and it persists only
through `save_state` (`m_data.multifetch_data`) and comes back only through `load_state`.

- `multifetch_data` is a row of the world m_data manifest (`xrr_world_mdata.script`), so it rides
  `WORLD_MDATA`: the rotation diff, the join (`xrr_world_mdata_send_join`) and on demand.
- **Host:** the `xr_effects.multifetch_on_job_descr` wrap in `xrr_patch_quests.script` runs the
  original, then, when hosting, `tasks_multifetch.save_state` and
  `XrrWorld():TouchWorldMData("multifetch_data")`. The `save_state` puts `_M` into m_data before the
  publish: after a host load with no `multifetch_data`, m_data would not hold `_M`, and the rotation
  would ship a delete.
- **Peer:** the `xrr_world_mdata.on_apply("multifetch_data", …)` handler runs vanilla
  `tasks_multifetch.load_state`, which rebinds `_M` to the delivered table. Nothing else runs, so no
  offer news is posted.

The wrap covers every host-side run of the offer setup: the host's own dialog, the taskboard and
`capture_offer_message` serving a peer all call the same `xr_effects` entry. It is installed in
`apply()`, after `axr_main` has loaded every script; a mod that removes or renames the effect turns it
off silently.

## Targets and shadows

The host sends its `current_target` as a marker anchor
(`XrrJoinSync::resolve_task_marker_anchor`) and, with it, the target's section and position
(`task_shadow_of`). The peer resolves that anchor whenever the target functor runs, so a level
change or a mirror coming online moves the marker on its own.

`xrr_resolve_synced_target` (`xrr_net_client.script`) tries in order:

1. **The live target.** `resolve_live_target`: the host's object at its own id (`xrr_is_host_owned`),
   then the world-item map, then a direct `alife_object(host_id)` slot, accepted only if its section
   matches. An unchecked slot could hold an unrelated object.
2. **The squad anchor.** A squad target carries the commander's id, which resolves to nothing outside
   the bubble; `SquadAnchor` gives the squad registry's live anchor.
3. **A shadow.** A peer-local server object of the target's section at the host's position, created on
   demand by `xrr_create_shadow_npc`. A failed create blocks retries for 10 s.

If all three fail, the target functor returns the task's last target, so the map spot does not
flicker off.

**Shadows.** A shadow stands in for a target the peer's A-Life never holds: an NPC outside every
bubble, or one behind a spawn gate.
- `XrrAlife():CreateShadow` → `xrr_create_task_shadow` (`mirror/xrr_mirror_registry.cpp`) marks it
  as a shadow and pins it inside `register_object`, before any registration callback runs. It never
  goes online (no ghost NPC) and is never saved.
- It is unregistered from `story_objects`, because it inherits the section's story id and would block
  the mirror's claim to it ([xrr_mirror_story_identity.md](../journeys/xrr_mirror_story_identity.md)).
- There is one shadow per host id (`_G.xrr_shadow_dedup`). A meta change of more than 2 m or a new
  section replaces it.
- It is released in three ways:
  - when its target resolves live (`release_superseded_shadow`);
  - by the redundancy sweep, two seconds after `JOIN_PRE_COMPLETE`;
  - per level, when the entered level's task bulk re-seeds it (`xrr_release_level_shadows`).

  A same-level target outside the bubble keeps its shadow.

The same resolve-then-shadow pattern anchors stash map spots (`xrr_resolve_anchor_for_pda`) and the
assault task's enemy spot.

**The host re-sends a moving target.** The peer's marker sits on the position the host last sent. A
target that moves outside the host's online radius (about 825 m) changes neither the stage nor the
target id, so nothing else would re-send it. The `check_task` wrap therefore re-broadcasts when the
target has moved more than 50 m, at most every 5 s
(`check_task target DRIFT`). A squad target is skipped: peers follow it through the
[squad registry](world_sync_creatures.md#squad_registry-map-spots-beacons-offline-squads).

## Local tasks

`_G.xrr_local_tasks[task_id] = true` keeps a task on the machine that gave it. Two modules declare
local tasks: `xrr_patch_weather.script` (`hide_from_surge`, `hide_from_psi_storm`) and
`xrr_patch_paw.script` (`task_placeable_waypoint`). PAW itself is switched off in a session
(`switch_off_in_session`: its callbacks unregistered, `paw_enabled = false`, the `st_xrr_paw_disabled`
notice), and shared map marks replace it ([coop_ui.md](coop_ui.md)). The PAW declaration stays for a
waypoint task carried in the host's save.

Five places check `XrrJoinSync::xrr_task_is_local`, all on the wire side rather than at the Lua
callers: the four senders (`xrr_pda_send_task_update`, `xrr_pda_send_forced_task_state`,
`xrr_pda_send_quest_accept`, `xrr_pda_send_quest_reward`) and the join bulk's per-task filter. The pstor essentials skip a
local task's keys too (`XrrPstorEssentials::is_local_task_key`). The check has to sit in the
senders: a peer's accept is sent not only from a locked dialog but from any giver with a live npc id.

On its own machine a local task keeps its condlists, and its functors answer locally. A local task
given on a peer still loses `on_init` and `give_reward` there: those cuts key on `XrrPeering`
alone. The weather tasks have neither, so this does not matter today.

Pseudo-ids (`__drx_*`, `__barrier_*`, `__dlg:*`, `__companion_*`, `__yan_*`, `__arena_*` and
others) are never in the table and always pass.

## The silent restore

A peer builds the host's tasks with `give_task`: its engine never saved them, so `load_state` cannot.
`give_task` is vanilla's acceptance path, so each give would pop "New mission" and the storyline fade
text. The host sends the whole task bulk on every join and after every level transition, so every
quest would pop again.

- `OnJoinTask` gives with `_G.xrr_restoring_tasks` set. The `news_manager.send_task` and
  `actor_menu.set_fade_msg` wraps return while it is set. Both notices fire synchronously inside
  `give_task` (the task-state callback, `CGeneralTask:__init`), so the window covers them. The journal
  entry and map spot are not affected.
- With the give, `arm_task_restore_silence` mutes that task's "Mission updated" for 8 s.
  `check_task` pops it on a bare target-id change, which the fresh anchor causes.
- A host accept during the session still pops on the peer (`OnPlayerTask` is not gated): the journal
  is shared, so a new task is news. A same-stage `TASK_UPDATE` (a target move) is muted; a stage
  advance pops once.

## Team progress on the host

The host's status functors read the host's actor. The wraps in `xrr_patch_quests.script` make them
read the party.

**Counting.** `XrrAlife():PartyItemCount(sec)` sums the connected peers' holdings of a section from
PeerDb, the host's own excluded. A disconnected peer's items do not count, and return when it rejoins
(PeerDb keeps its inventory). `xr_conditions.actor_has_item`, `_amount` and `_count` wrap the installed
originals (`apply` in `xrr_patch_quests.script`): the original runs first, and only when it returns
false while hosting with peers is the party count added (`_amount` and `_count` compare host plus party
against the threshold) †.

**The team pass.** For a presence functor (`actor_has_fetch_item`, the DRX retrieve and stash
functors, multifetch's required items), `task_watch_entry` records the sections and counts it needs.
The watch sets are built lazily by the hosted `check_task` (solo never builds them) and reset by
`give_task` and the session cleanup; there is no first-update rebuild †. After the original
`check_task`, which resets the stage to 0 every tick the host lacks the items, the
wrap raises the stage to 1 when the party together has them. The raise sticks, because
`stage_complete` is read lazily by the dialog and completion queries, not inside `check_task`.

**Tasks that track an item by id.** RIOC (`recover_item_on_corpse`), delivery, measure, fate,
`recover_mutant_data`, the anomaly scanner and chimera scan follow one alife id and look for it in the
host's actor. To vanilla an item a peer holds is therefore gone, and a peer rejoin re-mints the peer's
inventory under new ids, so the id itself goes stale. Each wrap therefore:
- advances the stage when a peer holds the item's section;
- holds a `fail` instead of returning it, because PeerDb can lag a pickup by a tick. A genuinely
  destroyed item parks the task instead of failing it while peers are connected.

**A section stands in for an id only where the section is unique.** `PartyItemCount` and
`ConsumePartyItems` match on the section string; neither can tell a quest instance from an identical
personal item. Before adding a section-keyed check, rule out a section that is (a) rolled from a pool,
(b) minted by another mod, or (c) ordinary gear.
- Unique: `recover_mutant_data_device`, the `rioc_*` sections, `jup_b32_scanner_device`,
  `chimera_scan_device`, `main_story_1_quest_case`.
- Not unique, accepted: delivery's `quest_package_N`. GAMMA's RF Receiver turns a found package into
  the same section, so a peer's RF reward can advance a delivery, and the turn-in may consume it
  (`remove_delivery_item` says so). The user chose not to fix this.
- Not unique, accepted: fate's `detector_radio` and measure's `detector_anomaly` are bought gear, so a
  peer's own detector moves the task from stage 0 to 1.
- Kept by id on purpose: two NTA stash tasks share `nta_quest_documents`, so `xrr_patch_nta.script`
  keys on `target_id`.
The fix for a non-unique section is an id plus a section fingerprint, not a return to the id alone
([alife-objects-ids.md](../engine/alife-objects-ids.md#deferred-and-id-keyed-queues)).

**Turn-in.** Vanilla's frar, `multifetch_remove` and `remove_item` walk only the host's inventory.
1. The `task_complete` wrap (polled every frame) holds a completing task until the party's share has
   moved into the host's actor (`GatherPartyItems`), or 2 s pass. Holding skips the original, which
   leaves `forced_status` unconsumed.
2. The vanilla `on_complete` then prices and removes the items as in solo.
3. After the replay, `ConsumePartyItems` takes any remainder from the peers. Each removal by id is an
   `ITEM_REMOVE(CONSUME)`, so PeerDb drops the record at once (`ArmQuestConsume`). It never splits a
   stack: the last instance is taken whole, where vanilla would give change. A split needs a host
   state fact aimed at the peer's own hands, which `xrr_apply_item_state` refuses.

- `start_gather` asks only for the shortfall over the host's own count (`get_personal_item_count`)
  and returns false when nothing moved, so a task with nothing to gather never waits. A wait record
  left 1 s past its deadline (a completion that failed while held) is dropped. The needed sections
  come from `completion_need_by_sec`, which `task_callback` also uses for the consume backstop.
- `XrrAlife():GatherPartyItems` → `xrr_gather_party_section` (`sync/xrr_possession.cpp`) moves
  candidates into the host's actor, in the order below, until the shortfall is covered, with
  `xrr_transfer_item`: vanilla trade events, PeerDb updated.
- Gather and consume share `collect_party_candidates`: connected peers only, items with a host entity
  under the avatar, belt copies last (GAMMA's frar never takes a worn artefact), then smallest first.
  A multi-use section counts uses; an item that cannot be split moves whole, and its leftover uses
  stay in the host's inventory.
- Multifetch's optional items are not gathered; they stay with whoever holds them.

**Barrier defense.** Vanilla `distance_to_barrier` measures object id 0, the machine's own actor.
`install_barrier_party_distance` (`xrr_patch_task_guards.script`) replaces it on the host with the
nearest of the host actor and every alive avatar, in XZ like vanilla's `dist2d_sqr`. One minimum
serves both tests: `le` means someone is within, `ge` means everyone is beyond. So a peer alone can
arm the assault. On a peer the condition returns `false`.

**Pump station defense.** Vanilla `tasks_pump_station_defense` (GAMMA's Quests Rebalance copy differs
only in rewards) measures the host's actor at every stage, and keeps its state in a file-local `M`.
`install_pump_station_defense` (`xrr_patch_quests.script`) reaches `M` through the module's own
`save_state` and wraps `gd_task_status_functor` on the host, after vanilla runs:
- stage 0 (arrival within ~55 m) and stage 2 (within 5 m of the dead sniper on the tower, which starts
  the attack) advance for the nearest player; stage 0's arrival body (the sniper's Mosin, the intro
  news) is copied from vanilla;
- stage 3 fails only when every player is beyond ~55 m. The wrap holds vanilla's host-distance `fail`
  and runs the completion check vanilla skipped. `warning_message` / `escape_message` are muted while
  a player is in range, and the warning latch is cleared after a mute. The warning still needs the host
  within ~55 m (vanilla returns `fail` before it); both show on the host's HUD only;
- the commander's "ready" answer (`give_before_attack_talk`) runs on the host through
  `xrr_dialog_delegate`. The commander's quest dialog reaches the peer as a start dialog
  ([npc_mirror_sync.md](npc_mirror_sync.md#talking)).
`aggro()` still asks only whether a guard targets the host's actor, so a peer shooting the guards does
not fail the task.

**Zaton SIN defence** (GAMMA's Blobs Zaton SIN Defence). Its status functor starts the defence within
15 m and fails it beyond 200 m (in a wave and between waves) of the host's actor.
`xrr_rewrites/xrr_zaton_sin_defence.ltx` rewrites the three tests to the nearest alive player
(`XrrPlayers():NearestPlayerDistSqr`), so a peer can start and hold it; spawns stay on the host †.

**Measurement ambush.** `measure_arm_peer_ambush` (`xrr_patch_quests.script`) spawns the ambush when a
peer reaches the target, since only the host runs the status functor. It is armed only when the
installed `measure_task` has the ambush: `apply` probes its compiled constants once and logs
`measure_task ambush present` / `absent`. A copy that comments the block out (Oleh's Tasks Crash
Fixes in GAMMA 0.9.5.1) gets no ambush for anyone †.

**Other party-aware wraps.** The Lost to the Zone held-item tasks (`LOSTZONE_HELD`), the agr_u boss
documents, the assault "Unknown enemy" spot (`TASK_ENEMY_SPOT`) and the peer's measurement HUD
(`peer_measure_update`, because the status functor that opens it does not run on a peer). A peer
placing the anomaly scanner (`itms_manager.use_place`, whose `alife():create` returns nil on a peer)
sends it to the host as a stash deploy with the `__no_spot` sentinel (`xrr_patch_client.script`); the
host places it with no map spot or stash bookkeeping (`xrr_net_server.script`).

## Rewards

A completed task sends one combined `QUEST_REWARD` (`xrr_quest_reward.broadcast`), plus a second one
when it is a fetch task (below). It merges three sources:

1. **The task's fields.** `reward_money` and `reward_item` (`xrr_quest_reward.extract`), which vanilla
   pays through `give_reward` and not through an effect. `extract` splits `reward_item` like vanilla's
   `parse_names` (any punctuation separates, a repeated name is one more copy). While hosted, a wrap of
   `task_objects.CGeneralTask.give_reward` records vanilla's own condlist picks by swapping
   `pick_section_from_condlist` for the duration of the call, so peers get the host's pick and a
   `%effect%` in the pick runs once †. Any item section that does not exist is logged and dropped on the
   host (`append_spawnable`), since a peer asserts on spawning it †.
2. **The `on_complete` effects.** The reward effects with a `REWARD_CAPTURE` entry in
   `xrr_patch_quest_story_effects.script` capture when they fire from a condlist on the host. While
   `_G.xrr_completing_task_id` is set, the capture goes into an accumulator, which the broadcast
   drains after the replay. The other effects in `SUPPRESS_ON_PEER` (`reward_stash`, `give_treasure`,
   `drx_sl_money_task_payment`, …) only stop running on a peer; nothing relays them. Most captures relay the
   call: the blob carries `@<effect>:<args>`, and the peer's `OnQuestReward` runs its own installed
   effect, so it gets the mod's formula and its own random roll. `reward_random_money_by_dist` sends
   the host's money delta instead: its task var is cleared by the same `on_complete`.

   - `relay_call(name)` builds `@name:arg1:arg2…` with every argument `tostring`'d and money 0. The
     relayed set: `reward_money`, `reward_random_money`, `reward_exact_money`, `reward_item`,
     `reward_random_item`, `drx_sl_reward_random_rifle`, `drx_sl_reward_random_artefact`,
     `increase_rank`, `decrease_rep`, `devushka_quest_one_reward`, `give_letter` (so each peer checks
     its own unlocked note).
   - `give_actor`, `give_item` and `give_items` send plain sections, which the peer creates with
     `alife_create_item`. `give_item` and `give_items` send them only when vanilla's target is the
     host's actor (a task completion runs with `npc = db.actor`); an item given to an NPC reaches its
     mirror as an ordinary object †.
   - The host measures a money delta (`db.actor:money()` before and after) only for an outermost,
     hosted, condlist-fired captured call.
   - **Peer:** `OnQuestReward` splits the blob on `,`. For an `@` entry it calls the peer's wrapped
     `xr_effects[eff]` with the `:`-separated string arguments; a client outside a condlist is not
     suppressed, so the wrapper runs the original.
3. **Dialog payouts**, registered with `xrr_quest_reward.add_pending`: the barrier defense hand-in
   pays inside Lukash's dialog, before `task_callback` runs.

- Captures are found by the effect call, not by the task's ini text, so an effect wrapped inside
  `=script(...)` (the RIOC family) is covered.
- Only the outermost wrapped effect captures (`_G.xrr_in_reward_effect`); a reward effect calling
  another would otherwise pay twice.
- Goodwill is not captured: the C++ goodwill setter hook shares the host's actual write.

**Fetch pay.** frar (vanilla `tasks_fetch.script`) prices the item and pays through
`xr_effects.reward_random_money(actor, npc, {min, max})` from a 1 s `CreateTimeEvent` after the
replay. The frar wrap, only when hosting and inside a completion, shims `_G.CreateTimeEvent` for the
call so frar's own `delay_reward` action runs with the task id set (`call_binding_pay`); only the
`reward_random_money` that action makes outside a condlist relays, so a frar that returns early relays
nothing and another host pay in the same second is not mistaken for it †. One fired from a condlist is
a real reward and captured as such. The host is paid by vanilla, and the same
price range goes to peers as a second `QUEST_REWARD` (`fetch pay relayed`). Each peer rolls its own
±10 % over the installed frar's price, so condition, the artefact factor and GAMMA's pricing rules all
apply.

`multifetch_remove` pays the host directly. Its money delta joins the accumulator
(`install_host_after_hooks`, `xrr_patch_task_guards.script`), so every player gets the same figure, as
in vanilla.

A failed task sends its captured `on_fail` penalties the same way (`broadcast_fail`), and sends
nothing when there are none. Other senders of `QUEST_REWARD` stand outside any task: a reward effect
fired from any condlist on the host outside a completion (id `restrictor`: restrictors, NPC logic,
smart terrains), the arena payout (`__arena_reward`) and the Yantar psi helmets (`__yan_*`).

No reward amount is re-derived from a copied formula: the old `calc_fetch_money` and `eco_rewards`
copies are gone ([decisions](#decisions-that-stand)).

**A peer applies a reward only after its world's progress restore** †. The peer is the only writer of
its own money, rank, reputation and statistics; a host credit is a message the peer applies after
its restore, because the restore at every `CLIENT_READY` SETs them from PeerDb. A reward could not be
credited by the host anyway: `@reward_random_money` is the peer's own roll, `@reward_money` uses the
peer's economy factor, and rank and reputation go through the mod-scaled `increment_*`. So while
`XrrWorldEntry::progress_restored` is unset, `peer_parks_credit` (`net/xrr_net_rpc.cpp`) parks a
`QUEST_REWARD` or a `STAT_INCREMENT`, and behind one already parked so none overtakes an older one;
one behind a held `LOAD_LEVEL` is held with it. The `PEER_STATS` restore sets the latch, and
`XrrNetManager::replay_parked_credits` dispatches the parked ones right after that frame's
`dispatch_pending`; `handle_load_level` clears the latch and keeps the list. Both rows reach and are
scoped `WORLD`, so a reward sent while a peer loads reaches it and a copy queued at its cross-level
`LOAD_LEVEL` survives; both are parked and land once. A first joiner past its rows cut gets a reward
the party earns during its join. A save load drops the list, so a reward from a discarded timeline
is not applied; a session end drops it too, and that reward is lost: the one loss the model accepts
([player_sync.md](player_sync.md#host-credits-and-the-restore)). A same-level reload keeps the list,
but its queued backlog, rewards included, is dropped with the world it discards.

## Dialog actions the host runs

A dialog action runs on the machine of whoever is talking, and a peer cannot run one that reads the
host's A-Life or creates a world object. Such an action is sent to the host as a pseudo-id:

1. **Peer:** the wrapped action sends `QUEST_ACCEPT` with a pseudo-id and the locked NPC's host id,
   and does nothing locally.
2. **Host:** `OnQuestAccept` finds a handler in `_G.xrr_story_quest_handlers[pseudo_id]`, opens the
   peer-dialog window, records the sender in `_G.xrr_quest_accept_conn` and runs the handler in a
   `pcall`.
3. **Host:** the handler runs the vanilla action against the host's actor and the NPC.
4. **Peer:** the result comes back through the normal channels: a task through `TASK_UPDATE`, a reward
   through `QUEST_REWARD`, a spawn through the world rows.

`xrr_dialog_delegate.run_on_host(module, fn)` installs both halves for one function (`__dlg:<module>.<fn>`).
Older routes register their own: the DRX gives below, the Yantar psi helmets (`__yan_*`), the barrier
hand-in (`__barrier_<variant>_done`) and the arena payout (`__arena_give_reward`).

`dialogs_yantar.give_player_bad_psi_helmet` / `give_player_good_psi_helmet` wrap the installed original
(so GAMMA's Economy price stays); the wrap then shares the helmet and, for a peer, sends the
`__yan_*` pseudo-id. The host's copy runs the original with `relocate_money_from_actor` stubbed, since
the peer already paid †.

The ISG storyline's free helmet (Hernandez, `dialogs_lostzone.give_actor_good_psi_helmet`) charges nothing
and gives no task, so it takes the plain `run_on_host` route: the host runs it and then shares the helmet
with the same `@xrr_give_psi_helmet:good` effect. The peer who talked gets the shared copy like any other
peer. GAMMA's three overrides of `dialogs_lostzone.script` keep vanilla's body for this function.

A `__dlg:` handler runs as the host's actor on purpose, with no identity swap. Of the delegated rows
(five in `xrr_patch_quest_story_dialogs.script`, `give_before_attack_talk` in `xrr_patch_quests.script`,
twelve New Storylines rows in `xrr_patch_new_storylines.script`), only this helmet reads `db.actor`, and
there the host is meant to get its own copy: psi restrictors read each machine's own inventory. Run as
the talker, the host would get none, and the talker could get two: its avatar's, and the shared one,
whose `db.actor:object` check cannot see an item that has not onlined yet †.

### DRX questlines

DRX keeps its storyline state in the actor pstor (`drx_sl_current_honcho`, `drx_sl_current_task_number`)
and reads A-Life (`section_logic`, `is_alive(honcho)`), which only the host has. Run on a peer, its
generators fall back to "go meet Sidorovich again" and fork the chain. `xrr_patch_quest_drx.script`
routes them:

| Peer call | Pseudo-id |
|---|---|
| `dialogs.drx_sl_give_sl_task` | `__drx_sl` |
| `dialogs.drx_sl_give_cf_task` | `__drx_cf` |
| `dialogs.drx_sl_give_mechanic_task` | `__drx_mc` |
| `xr_effects.drx_sl_meet_random_honcho` | `__drx_meet_random` |
| `xr_effects.drx_sl_decrease_sl_tasks_count` | `__drx_decrease` |

**The host must regenerate `dialogs.last_task_id` first.** Vanilla's give reads
`dialogs.last_task_id`, which the `drx_sl_text_*` precondition set, and that precondition ran on the peer. With it
nil, vanilla gives nothing but still runs `disable_info("drx_sl_meet_honcho_<old>")`, which silently
completes the old meet task. `run_drx_give_on_host` calls the matching generator, then
`trigger_job_func` and `trigger_fetch_func`, then the vanilla give.

**A completion replay must not generate on the peer.** DRX storyline tasks have
`on_complete = %=drx_sl_meet_random_honcho()%`. The engine replays `on_complete` on both machines, and
the peer's override routes its call to the host, so one completion produced two meet tasks. The peer's
`task_callback` therefore sets `_G.xrr_host_driven_task_effect`, and both DRX effect overrides return
while it is set. The host owns meet generation and the task counter. Vanilla also tracks one honcho in
one pointer (`drx_sl_current_honcho`); with two meet tasks live, the wrong one's info portion is disabled
and the right one never completes.

On the peer, `xrr_drx_task_received` writes `drx_sl_current_honcho` from each received meet task, and
`xrr_drx_on_task_complete` disables the gate info portions that hide stale
dialog options. A change-factions task is attributed to its requester: the host stores
`{ netid, nick }` per task id in its actor pstor key `xrr_local_cf_task_owner` (the `xrr_local_` prefix
keeps it off the wire; it survives a save load and a level change). On completion the faction change
goes to that netid (`SendFactionSetTo`, to the peer's current connection) only if
`PeerNickByNetid(netid)` is not empty; otherwise it is dropped with a log and never applied to the
host's actor †.
Known gap: a peer that is offline at completion still loses the change; one that reconnected in between
gets it †.

### The host is not talking

While the host serves a peer's dialog, its own actor is in no dialog. Vanilla generators guard on
`db.actor:is_talking()` before `GetTalkingNpc()`. Without help, `on_init_fate_task` wrote no
`save_var` (the empty fate title) and `validate_measure_task` failed (measure tasks were never offered
to peers).

`set_peer_dialog_npc(entry)` opens and closes the peer-dialog window, always both halves together:
- `_G.get_speaker` and `mob_trade.GetTalkingNpc` are wraps of the originals: they return the peer's NPC
  only while the host serves a peer's dialog, and the original answer otherwise (so another mod's wrap
  of either chains) †;
- `XrrAlife():SetPeerDialogActive(true)` → `xrr_set_peer_dialog_active` makes
  `CScriptGameObject::IsTalking()` return true for the actor.

The override only changes what the read returns; it never calls `StartTalk`, so a host that is really
in a dialog is not disturbed. One global flag is enough for several peers:
- inbound messages dispatch one at a time on the main thread;
- the quest handlers never nest;
- the NPC lock gives each NPC to one player.

With `is_talking()` true, vanilla's news helpers would post into a talk menu the host
does not have, so `send_task`, `send_treasure`, `relocate_item` and `relocate_money` close the window
around their call (`without_dialog_sham`).

## Info portions

The actor's info portions are one bidirectional channel. A give or a disable on any machine goes to
the host, which applies it and forwards it to the other peers (`xrr_send_any` with the originator,
`net/xrr_rpc_join.cpp`). The join sends the host's whole set in `JOIN_INFO_PORTIONS`.

**Some names stay on their machine.** `xrr::infofilter::is_local` (`net/xrr_info_filter.cpp`) never
sends a `ui_*` name, the names in `kLocalInfoPortions`, or a name a patch registers with `block`:
- window flags (`inventory_wnd_open`, `dialog_wnd_open`, …);
- sleep and physical state;
- names derived from each machine's own actor position;
- per-machine one-shot latches;
- the `barrier_defense_*_first_spawn` / `_announced` pair, which is coupled to host-only mdata.
  `barrier_defense_*_finished` is sent: it gates the peer's hand-in with Lukash.

**Why a churning name breaks dialogs.**
- *Mechanism:* every actor give or disable while the talk window is open makes the next frame rebuild
  every answer button (`CActor::OnDisableInfo` and its give twin in `actor_communication.cpp` call
  `TalkMenu->NeedUpdateQuestions`). A click needs mouse-down and mouse-up on the same button instance,
  which takes 4–10 frames. A name flipping at 2–5 Hz makes the options unclickable with no visual cue;
  keys 1–9 still work.
- *Why the echo guard cannot help:* when each machine's scripts derive a name differently, the gives
  are not echoes. Give and disable then alternate at round-trip rate.

**Diagnostics.** `xrr_infoportion_diag_event` logs `InfoP send|recv ±<name>` (rate-limited, marked
`[talk-open]`) and an `INFO-PORTION OSCILLATION: <name>` line at four events in 5 s. It is silent
without peers and stays in the build: a tester log names the next offender.

**Join replay.** A peer's join is a new game on that machine, so any state machine the peer evaluates
locally re-fires its past transitions: news lines and task gives from beats the host saw hours ago.
The fix is not to evaluate it on the peer, never to filter its effects by name. A silent catch-up
filter also fails on `on_game_timer` beats: the restrictor parks at the timer section, looks settled,
and the timer fires later in live play. Restrictors now follow this rule: the host evaluates them
for every player and replicates each section switch
([restrictors and doors](world_sync_objects.md#restrictors-and-doors)).

## PDA news

Host news is local unless its origin is declared shared. A peer never broadcasts news.

**The seam.** Every `give_game_news` reaches `_give_news`
(`script_game_object_inventory_owner.cpp`), which calls `xrr_queue_game_news`
(`net/xrr_rpc_world.cpp`) after vanilla's `AddGameNews`. It returns unless `hosting_peers()` (host
and `has_active_peers()`) and `news_is_shared()`:
1. inside a suppress scope (`xrr_without_news_broadcast`): local;
2. inside a share scope (`xrr_with_news_broadcast`): shared;
3. otherwise shared only if a frame on the Lua stack belongs to a declared origin (`origin_on_stack`).

Both scopes are depth counters, because a scope wraps arbitrary Lua that can re-enter. A queued line
is decompiled for i18n at once (`XrrNewsI18n::decompile`) and flushed once per tick by
`xrr_tick_pending_news` as `GAME_NEWS`; the peer's `xrr_receive_game_news` rebuilds it in its own
locale.

**Sound.** `xr_sound.set_sound_play(AC_ID, …)` calls `xrr_set_news_sound`
(`xrr_patch_common.script`), which keeps the sound only when the caller's context is shared. The flush
attaches it to the tick's first line, so a local line's sound never pairs with a shared line,
whichever order vanilla calls them in.

**Declaring an origin.** `xrr_share_news_from(name | fn)` (`net/xrr_net_script.cpp`): a string
declares a whole script, a Lua function is captured by its source and first line (a C function is
refused, logged `shared origin refused`). `frame_is_origin` matches a function by
`(source, linedefined)`, a script by its chunk name's basename, case-insensitive. Origins are cleared
whenever scripts are registered, i.e. with each VM rebuild.
- A coroutine's frames are not on the main stack, so its lines stay local.
- A function declaration misses a line from a `CreateTimeEvent` closure created inside it and from a
  `return funnel(...)` tail call (LuaJIT drops the frame). A whole-script declaration survives both.
- Declare the origin, never a funnel: `dynamic_news_helper.send_tip` and `news_manager.send_treasure`
  carry personal and world lines alike.

**Scopes.** `xrr_with_news_broadcast` / `xrr_without_news_broadcast` are raw `lua_CFunction`s: they
forward the arguments and all results, run `fn` under `lua_pcall` with a traceback, and re-raise only
after the scope object is destroyed. A Lua error is a foreign SEH exception under `/EH-` and would
skip the destructor, pinning the scope open.

**Timers inherit a share scope.** `patch_time_events_inherit_news_share` (`xrr_patch_common.script`)
replaces `_G.CreateTimeEvent`. When `xrr_news_share_scope_open()` holds (share depth, no suppress
depth, hosting peers), it stores `xrr_with_news_broadcast` as the callback and the real one as its
first argument, with no closure. A declared origin does not carry over to its timers.

**What is shared.**

| Kind | Origins |
|---|---|
| Scripts (`declare_shared_news_origins`, `xrr_patch_common.script`) | `dynamic_news_manager`, `xr_remark`, `mob_remark`, `sim_offline_combat`, `tasks_defense`, `z_barrier_defense_emission_fix`, `tasks_guide` |
| Functions (same place) | `sound_theme.npc_sound.play` (actor and object sound themes stay local), `dialogs_mlr.show_goodwill_change_message` (follows the shared goodwill write), `dialogs_agr_u.send_news_agr_u_bandit_boss_on_going` (if the module exists) |
| RF packages (`xrr_patch_rf_packages.script`, host only) | `tb_radio_thing`, `failsafepackagespawn`, `checkrelationchange`, `remindaboutpackage`; the peer NOPs all four |
| Share scopes | the host's `check_task`, so a status functor's narration reaches the party; replicated restrictor condlist picks (`patch_pick_news`, `xrr_patch_restrictor_logic.script`, keyed on `storage_of(npc).xrr_local == false`); xrRazom's join and leave tips (`deferred_tip`) and the stash-cleaned `send_treasure` in `xrr_net_server.script`; the host's PDA stash reveal roll (`on_pda_stash_reveal`, `xrr_patch_pda.script`); the NTA party trigger tips (`xrr_patch_nta.script`) |

The host-only origins are not run on the peer: DNM is silenced there, `GossipTaskDRX` and
`RadioInHeli` included, and `tasks_defense` / `tasks_guide` have their first update NOP'd
(`xrr_patch_client.script`). `xrr_net_server` uses scopes rather than a whole-script declaration.

**Always local.** Task notices: `send_task` runs under a suppress scope, because each machine pops
them from its own synced task state. `relocate_money` and `relocate_item` too
(`patch_relocate_news_local_only`, `xrr_patch_common.script`): a declared origin such as
`tasks_defense` gives tasks and rewards, and every machine pops those notices itself.

## Achievements

Each machine earns achievements by running vanilla's functors on its own actor. xrRazom shares the
unlock bit; each recipient then replays the reward that belongs to its own actor
(`xrr_achievement_sync.script`, `sync/xrr_achievement_sync.cpp`).

1. **Originator:** vanilla's listener applies the local reward. The xrRazom listener, registered after
   it, sends `ACHIEVEMENT_EARNED` (`XrrPda():SendAchievementEarned`) unless a remote apply is in
   progress.
2. **Host, from a peer:** `handle_earned` calls `OnPeerAchievementEarned` inside
   `AchievementApplyScope`, which mutes re-sending, then forwards the name to every other peer.
3. **Recipient:** `OnAchievementEarned` (the host: `OnPeerAchievementEarned`) runs the installed
   `game_achievements.<name>_rewards()` inside the C++ `AchievementApplyScope`, then sets the bit
   (`apply_earn`). Every handler returns early if the bit is already set †.
4. **Join:** Phase B sends `JOIN_ACHIEVEMENTS`. `OnAchievementBulk` sets the bits only: a joiner gets
   no retroactive money.
5. **A peer before its world's progress restore** parks both `ACHIEVEMENT_EARNED` and
   `JOIN_ACHIEVEMENTS` in wire order ([rewards](#rewards)). `ACHIEVEMENT_EARNED` reaches `WORLD`,
   so a loading peer gets an earn sent meanwhile. An earn kept across a level change or sent during
   the load precedes the bulk on the wire, so its replay runs the reward before the bulk sets the bit, and
   Iron Curtain's money is not overwritten by the restore †. A peer's own earn checks in that short
   window see the bits unset, as they did before the bulk landed.

Rewards fall into three kinds:

| Kind | Replayed on | Achievements |
|---|---|---|
| A passive check (`has_achievement`) | nobody; the bit is enough | most, e.g. `heavy_pockets` (trader stock) |
| A one-shot on the actor | every recipient, the installed `<name>_rewards` | `iron_curtain` (40000), `wishful_thinking`, `absolver`, `collaborator` (faction unlocks) |
| A world spawn | every recipient runs it, but a peer's stash spawns are NOPs, so the host's alone take effect | `tourist` (three random stashes; the stash sync carries them) |

An achievement with no `<name>_rewards` function only gets its unlocked bit; a new achievement needs
no entry in xrRazom. The unlock line is local news, so it appears once on each machine †.

## The actor pstor

The ownership model (the essentials allowlist down, the peer's own keys into PeerDb, m_data through
the manifest) is in [session_lifecycle.md](session_lifecycle.md#actor-pstor-and-m_data). What it means for quests:

- **Quest state is the host's.** The allowlist is mostly the quest layer: task-id keys with their
  `_fetch` / `_fetch_count` derivatives, `*_target_id`, and the DRX storyline cursor (`drx_sl_*`). A
  peer reading a quest key gets the host's value: at join through `JOIN_ACTOR_PSTOR`, then per task
  through `TASK_UPDATE`.
- **A task table is shared.** `pstor[task_id]` has two writers. Every apply merges field by field: the
  host's fields win and the peer's own fields survive (`xrr_pstor_apply_host_value`).
- **Anything else is the player's.** A host key outside the allowlist never reaches a peer, whatever
  its name; a peer's own key is kept in the host's PeerDb (`PEER_PSTOR`) and restored at rejoin. The
  `xrr_local_` prefix has no effect on the actor pstor: it filters only the NPC pstor snapshot that
  rides `NPC_LOCK_RESULT` (`pstor_strip_key`).

## The Bar arena

The Rostok arena works in co-op. The design decisions:
- all players enter together and fight the same (mirrored) enemies;
- each player gets their own loadout and their own gear back;
- every player gets the full reward.
Betting is not supported.

How it is done (`xrr_patch_common.script` unless stated):
- **The fight logic is the host's.** The arena announcer (`bar_arena_comment_1`) is a sequential ladder
  `@1..@8` and also the exit driver (`=bar_arena_teleport_2` on its victory sound). A peer evaluating it
  from its own start at `@1` was the original instability. Host-authoritative restrictors evaluate it
  on the host and relay its effects to the owning peer.
- **The doors wait for everyone.** The three door zones (`ALL_PLAYERS_ZONES`) count as entered only
  when every alive player is inside (`AllPlayersInside`), and `bar_arena_actor_inside` requires it.
- **The walk-in.** Arena monsters are hostile by community, and a monster is not an inventory owner,
  so no Lua goodwill call can make it ignore an avatar. During the walk-in (`bar_arena_spawn_monstr`
  given, `bar_arena_monstr_ready` not yet) the engine's two enemy gates skip avatars
  (`xrr_arena_walkin_ignores`, `CMonsterEnemyManager::is_enemy`, `CEnemyManager::useful`). Otherwise the
  monster chases the free-moving avatar out of the pit and never reaches its waypoint.
- **Gear ownership.** Vanilla's `bar_arena_teleport_2` empties the whole gear box onto whoever exits.
  The wrap records the ids each machine deposits and restores only those. The record is persisted for
  a mid-match save: a peer's in `PEER_VAR` (`arena_deposit`), the host's in its own pstor
  (`xrr_local_arena_deposit`). A peer never runs `purge_arena_items`, which would release shared-id
  entities locally.
- **The reward.** `arena_give_reward` pays whoever talks to Arnie. A peer sends `__arena_give_reward`;
  the host pays itself and sends the captured amount as `QUEST_REWARD` (`__arena_reward`).

## Log lines that prove it

All under `[xrRazom][quest]` unless stated. Set `_G.XrrDebugTasks = true` on a peer for its per-task
`[xrRazom][task] OnJoinTask` lines.

| Line | Machine | Proves |
|---|---|---|
| `give_task HOST id=… -> broadcast`, `broadcast_task id=…` | host | A give and its `TASK_UPDATE` |
| `give_task PEER id=… -> SendQuestAccept[Fetch]` | peer | A peer accept went up |
| `OnQuestAccept … -> give_task`, `-> story handler for …` | host | The host ran the accept or a delegated action |
| `OnPlayerTask task=… anchor=… stage=…` | peer | A task update arrived |
| `SyncJoinTasks: task=…`, `SyncJoinTasks: N tasks` (`[xrRazom]`) | host | The join bulk |
| `check_task CHANGED`, `check_task target DRIFT`, `check_task TEAM PASS` | host | Re-broadcasts and the team pass |
| `[xrRazom][shadow] created / released …` | peer | Shadow lifecycle |
| `capture_offer_message ERROR` | host | An offer preview failed to capture |
| `task_callback COMPLETE`, `broadcast_quest_reward id=… money=… items=[…]` | host | Completion and the reward blob |
| `party consume id=… peers_remove=…`, `gather id=…` | host | Turn-in items taken from peers |
| `OnQuestReward task=…` | peer | The reward arrived |
| `fetch pay relayed id=…` | host | frar's pay went to peers |
| `INFO-PORTION OSCILLATION: <name>` (`[xrRazom]`) | either | A churning info portion |
| `[xrRazom][achv] …` | either | The Lua achievement handlers and the local forward |
| `AchievementEarned: applied …`, `SyncJoinAchievements: …` (`[xrRazom]`) | host | The host's apply and re-send, the join bulk |
| `SyncJoinActorPstor: N essentials (M dropped …)` (`[xrRazom]`) | host | The join pstor |

## Decisions that stand

**Task text and local tasks**
- **Replicate the functors' output, not their inputs.** Text is sent because a functor may read any
  machine-local state; the pstor rider replicates inputs only where a peer-side reader needs them.
- **Text is sent unconditionally**, not only for sections with a text functor. The senders fire on
  give, stage, target, giver change, drift and once per join, never per tick, and the C++ join writer
  cannot read the task ini cheaply.
- **The host text enters through the functor wrap, not a `CGeneralTask` hook**: one mechanism covers
  `__init` and `check_task` with no ordering dependency, and no second `give_task` sanitiser.
- **The floor substitutes for nil and false, never for `""`** (a `""` the local functor returns is
  kept). Only a NULL pointer becomes a null `shared_str`; `""` is a valid title. The placeholder is a string-table id, translated where it is
  used.
- **No null guard in the engine's `xr_ToUTF8`.** The text replication and the floor keep a NULL title
  from forming; the same line also uses the title as a format string, and fixing one of two adjacent
  defects in an engine file is worse than neither. If it is ever fixed, fix both together.
- **Local tasks are checked at the wire senders**, not at their Lua callers, so a new caller needs
  nothing. The registry is a Lua table read from C++; an `.ltx` key was rejected because it would mean
  scanning every task section at startup; revisit if the list grows past a handful. A local task never
  reaches a peer, so no retraction message exists.
- **A blanket peer-side wrap can disable a mod's own recovery** (PAW's `end_waypoint_task` on a nil
  waypoint sits inside the target functor). Keep this in mind for any new blanket wrap.

**Offer and accept off the dialog**
- **Off-dialog availability and accept are xrRazom proper**, not a mod patch: any mod that generates or
  gives tasks off the dialog reuses them.
- **No wire change for the board**: N × `QUEST_LIST_REQUEST`, not one batched request with a sentinel
  completion. The peer needs a timeout anyway (the host may not reply), so a sentinel buys nothing and
  a shape change would break old installs. Revisit only if a caller needs request counts where
  head-of-line blocking matters.
- **Lock-first giver precedence**: preferring the argument would send a squad id on the dialog path and
  put the host's peer-dialog window on an id that resolves to nil.
- **Completion is counted inside `OnQuestListResponse`**, not through a registered callback or a cached
  reference: the dispatcher resolves `_G.OnQuestListResponse` by name on each call, so a mod that wraps
  the binding still reaches the count.

**Task state**
- **No periodic host → peer diff of the essential pstor keys**: it would be per-period Lua work on the
  host. The rider rides `TASK_UPDATE`, which is sent anyway.
- **Multifetch reuses the world m_data mirror** rather than a task-message field: `_M` is m_data a mod
  reads only in `load_state`, the case the manifest exists for.
- **Verdicts come only from `FORCED_TASK`** for every task except a local one, whose only authority is
  its own machine.
- **A general gap, not a mod patch.** QoL Bundle's `fetch_item_icon` exposed it, but the class is any
  peer-side reader of running-task state, so the fix is the rider, the manifest row and the verdict
  rule.

**Rewards**
- **Run the installed code, never re-derive an amount.** A reward reaches a peer as a relayed call (the
  mod's formula, the peer's own roll) or as the host's measured outcome, only when the effect reads
  host-only state. The old copied fetch formula dropped condition, `max_use`, the 50 floor and the
  artefact factor, and overpaid an artefact fetch about 2.5× on GAMMA. Rejected: a bigger copy,
  per-mod patches, a new message slot. What players see: one money news line per relayed effect, and
  with two or more peers each rolls its own random item.
- **Turn-in follows vanilla**: the party's share moves into the host's actor before completion and the
  installed `on_complete` prices and consumes it, rather than peer items being destroyed unpriced.

**News**
- **Local by default, shared by origin.** On a 577-mod pack, opt-out per site let every mod's personal
  tip reach every peer and doubled every system both machines run. The news `type` byte cannot
  classify: the common tip helpers and DNM all pass 0.
- **A misclassified line fails safe**: the peer loses that line, never gets pollution. This holds only
  because each host-only class is declared up front; an undeclared class loses all its lines.
- **Scopes where xrRazom computes authority; the stack walk only for third-party origins** whose entry
  points cannot be wrapped (registered callbacks hold the function value).
- **The restrictor scope is not a `bind_restrictor` declaration**: scheme-internal calls run on every
  machine and would double.
- **A mod effect registered via `register_effect` that raises news must run under the suppress scope on
  the host**, or the host's broadcast and the peer's replay double it.
- Cost: on a host with peers only, once per line, through the C API, with no Lua allocation.

## Known gaps

**Tasks**
- The peer's task text refreshes only when the host broadcasts (a give, a stage or target change, a
  giver change, a drift). A host text change without one of these leaves the peer on the last text.
- A functor that returns pre-translated text (PAW's does) ships the host's language; one that returns a
  string-table id translates on each machine. `xrr_note_translation` (`string_table.cpp`) is the rail
  if this ever matters.
- A `task_functor` entry assigned after `xrr_patch_task_guards.apply()` escapes the text and target
  guards.
- The var blob of `QUEST_LIST_RESPONSE` carries only scalar pstor values, so vanilla's per-task table
  stored under `<task_id>` never travels (`collect_task_variables` in `xrr_quest_serialize.script`
  also skips `xrr_local_tasks` entries). Moving that section onto `pstor_write_value` /
  `xrr_pstor_apply_host_value` would close it †.
- A pstor change inside a stage (e.g. `tasks_fate` writing `var.item_2_id` as the host nears the body)
  reaches the peer only with the next broadcast.
- The peer still gives a task locally on its own accept, before the host's `TASK_UPDATE`. Letting the
  update create it would be cleaner; `dialogs.last_task_id` and the DRX giver counters would need
  checking first.
- The host re-sends the whole task bulk after every level transition and re-gives each task through
  `give_task`; the silent restore hides it. A verdict sent during a peer's level transition reaches it
  (run by `tools/xrr_test/tests/forced_task_during_load.lua`); during a first join or a same-level
  reload it should too, not run †. A completion a peer missed while disconnected, or a verdict received
  but not yet consumed when its autosave is written (`forced_status` is not saved †), has no
  reconciliation path, and since verdicts come only from `FORCED_TASK` the peer's own condlists cannot
  complete it either.
- A completed quest can still look live after a load or level change, solo too: vanilla
  `CGeneralTask:load_state` does not restore `last_check_task`, and nothing clears `<tid>_fetch` or
  `_M[tid]`, so a stage-255 repeat record reads as running (QoL Bundle's `fetch_item_icon` marks its
  item).
- `wrap_fetch_setup` adopts any valid `<tid>_fetch` in a session, on the host too, so a re-offered
  repeatable fetch keeps the previous instance's item.
- A deferred `CreateTimeEvent` closure runs after the peer-dialog window closed, so it sees
  `is_talking() == false` and no talking NPC. Harmless today: `on_init_fate_task` only defers a news line.
- `_G.xrr_quest_avail_full` is cleared only on session cleanup; entries for NPCs long out of range
  linger, so a stale dialog can offer a task the host has since given away. Each board refresh or
  dialog open re-fetches.
- On a peer, `relay_forced_state` (`xrr_patch_quests.script`) sends every `set_task_completed` /
  `_failed` / `_cancelled` to the host as a verdict. It cannot tell a player's action from a script
  judging the peer's own world. GAMMA's two `surge_manager.script` overrides (Preblowout Murder, NPCs
  Die in Emissions for Real) cancel `faction_base_defense` from `on_level_changing`, so a peer that
  changes level should cancel the host's base defense †. Fair Autocomplete was the same shape and is
  patched per mod ([fair_autocomplete_tasks.md](../gamma/mods/fair_autocomplete_tasks.md)).

**Team progress**
- chimera_scan has never run in co-op.
- A peer cannot run the delivery turn-in line (its precondition wants the host id), and a
  peer-accepted delivery still spawns its package in the host's inventory, as vanilla does.
- A peer's copies of quest items are not removed when the task is cancelled or fails.
- Turn-in: the consume window (`CONSUME_WINDOW_MS`) is 2 s wide; items only PeerDb holds, with no host
  entity, are unreachable (`SHORT by …` in the log); the peer gets no "item removed" news; the dialog
  `relocate_item_*` and `xr_effects.remove_item` callers were never audited.
- Two fate tasks at once share the `broken_pda` section: a cross-match can skip a search, never fail
  it. The scanner's `use_place` drops the facing angle: its channel carries no rotation.

**Rewards**
- A `QUEST_REWARD` reaches only the peers holding a world when it is sent, and nothing re-sends it on a
  join. For the ISG psi helmet that blocks progression: psi zones read the local inventory, and
  Hernandez's dialog is closed by the replicated `hb_hernandez_search_labs_dialog_done`, so a peer who
  joins later never gets one. Whether Sakharov's offer stays open to a late peer is not checked.
- A reward parked on a peer whose session ends before its restore is lost: the host never held it
  ([rewards](#rewards)) †. `tools/xrr_test/tests/scope_survives_transition.lua` covers a reward kept
  across a transition; its apply after the restore is not run †.
- The DRX change-factions tasks (`drx_sl_*_cf_task_1`) charge a fee through
  `drx_sl_money_task_payment`, which is in `SUPPRESS_ON_PEER` with no capture, so the host pays it even
  when a peer did the task. The host's `xrr_local_cf_task_owner` record names the requester for the faction
  change; `drx_sl_change_factions` removes it when it runs, so routing the fee by it works only if the
  payment runs first (not checked).
- If frar finds no fetch item, nobody is paid.
- Vanilla frar keys every pay timer `delay_reward`, so two completions inside one second pay once,
  for the first task, on every machine.

**PDA news**
- Undecided origins default to local: `game_relations.send_news` (ceasefire), `xr_eat_medkit.broadcast`,
  actor and object `sound_theme` sounds, `tasks_mystery_of_the_swamps`.
- Not seen in play, but possible doubles: a `+info` inside a replicated restrictor's condlist reaches the
  peer by info sync, and the peer's own `actor_on_info` listener may raise the same line.
- `tasks_guide`: only the escort offer reaches peers; a peer cannot take the job.

**Barrier defense**
- A peer sees none of the `barrier_defense_news` tips: they fire from the condlists a peer does not run.
- The "stray more than 90 m" fail is the host's alone: only the host leaving fails the task.
- The weapon-matched ammo in the hand-in reward is not shared: vanilla derives it from the receiver's
  weapons, and the wire carries one item list.
- Not guarded, because unreachable on a peer: `on_barrier_defense_squad_death` and
  `barrier_defense_clean_flags`. `tasks_measure.script` indexes an unchecked `create_squad` result;
  only the peer's status-functor cut keeps it from crashing.

**Info portions**
- Scene togglers that each machine derives on its own can still churn while a talk window is open:
  `jup_b16_row_complete_1..4` and `row_bloks` (Oasis), `jup_a12_prisoner_invul`, `pas_b400_actor_far`,
  `esc_trader_*_played`, `sar2_monolith_rock`, `bar_arena_pause`, `zat_b18_dog_close` / `_open`. The
  class is open-ended (GAMMA adds more), so these are not blocked one by one.
- Synced on purpose: the `esc_2_12_*` and `zat_b51_*` trader-order machines, the `bar_arena_*` progress
  flags and the `info_portions.script` give cascade, which converges.
- `debug_mode_flag_on` is a per-machine latch (`net/xrr_info_filter.cpp` `kLocalInfoPortions`) †, but
  a host save written before that keeps a copy a `-dbg` peer replicated; it still disqualifies the
  host's hardcore achievement.

**Achievements**
- With a host in ironman and a peer not, the peer's PDA can read one more achievement than its total.

**Arena**
- With more than one peer, a player far from the arena can lose gear (pre-existing).
- The walk-in intro and "afraid" tips do not play on the peer.
