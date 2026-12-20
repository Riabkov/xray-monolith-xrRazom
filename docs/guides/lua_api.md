# xrRazom Lua API

Everything Lua-callable that xrRazom exports. The few methods xrRazom adds to
engine classes are listed in
[Additions to engine classes](#additions-to-engine-classes), and the script
callbacks it raises in [Script callbacks](#script-callbacks).

This is the reference. For *how* to make a mod co-op aware — which machine
runs what, and which tool to reach for — start with the
[modding guide](modding_guide.md).

Updating a mod from 1.4? See [Changes since 1.4](#changes-since-14); from 1.3,
read [Changes since 1.3](#changes-since-13) first.

Seven global accessor functions return seven singleton objects:

| Accessor | Lua class | Domain |
| --- | --- | --- |
| `XrrNet()` | `XrrNetType` | session, connection, config, global toggles |
| `XrrMcm()` | `XrrMcmType` | host-authored MCM settings, the peer's overlay reads |
| `XrrPlayers()` | `XrrPlayersType` | peer avatars, party list, peer→peer actions |
| `XrrMirrors()` | `XrrMirrorsType` | the companion roster |
| `XrrAlife()` | `XrrAlifeType` | entity lifecycle, tasks, quests |
| `XrrPda()` | `XrrPdaType` | the actor's own knowledge and record: knowledge grants, stats, ranking |
| `XrrWorld()` | `XrrWorldType` | world-state sync RPCs |

Plus a set of global functions (bottom of this doc).

**The accessors never return nil**, even in single-player — they are registered
at script-engine export time and the manager is lazily constructed on first
call. What *is* session-dependent is behaviour: nearly every `Send*` /
`Broadcast*` / `Report*` method self-gates and silently no-ops when there is
no session, or when called from the wrong side (host-only sends no-op on a
peer and vice versa).

xrRazom's own scripts never guard the accessors: they only ship with the dll.
The one exception is code that runs at the main menu of any exe — the
`modxml_*` injections — which gates once on
`get_console_cmd(0, "xrr_player_name")`. A third-party mod that must also run
on an exe without xrRazom guards the global itself: `if XrrNet then`.

## Contents

- [xrRazom Lua API](#xrrazom-lua-api)
  - [Contents](#contents)
  - [Changes since 1.5](#changes-since-15)
  - [Changes since 1.4](#changes-since-14)
  - [Changes since 1.3](#changes-since-13)
  - [Conventions used throughout](#conventions-used-throughout)
  - [`XrrNet()` — session / connection](#xrrnet--session--connection)
    - [Session state](#session-state)
    - [Starting / ending a session](#starting--ending-a-session)
    - [Settings](#settings)
    - [Cross-machine text (i18n)](#cross-machine-text-i18n)
    - [Extension hooks](#extension-hooks)
  - [`XrrMcm()` — host-authored MCM settings](#xrrmcm--host-authored-mcm-settings)
  - [`XrrPlayers()` — peer avatars \& party](#xrrplayers--peer-avatars--party)
    - [Identity / party list](#identity--party-list)
    - [Where the players are](#where-the-players-are)
    - [Peer vars — persistent per-peer key→value store](#peer-vars--persistent-per-peer-keyvalue-store)
    - [Avatar lifecycle (internal)](#avatar-lifecycle-internal)
    - [Peer → peer actions](#peer--peer-actions)
    - [Teleport](#teleport)
    - [Publishing this machine's own state](#publishing-this-machines-own-state)
    - [Save / transition coordination](#save--transition-coordination)
    - [Peer posture queries (for NPC-reaction logic)](#peer-posture-queries-for-npc-reaction-logic)
    - [Hits a peer deals](#hits-a-peer-deals)
    - [Wounded / rescue](#wounded--rescue)
    - [Disguise](#disguise)
    - [Warfare](#warfare)
    - [Animations](#animations)
  - [`XrrMirrors()` — mirror NPCs](#xrrmirrors--mirror-npcs)
  - [`XrrAlife()` — entities, tasks, quests](#xrralife--entities-tasks-quests)
    - [Entity lifecycle \& id resolution](#entity-lifecycle--id-resolution)
    - [Tasks](#tasks)
    - [Quest delegation (peer talks to an NPC that lives on the host)](#quest-delegation-peer-talks-to-an-npc-that-lives-on-the-host)
    - [Party-wide fetch items](#party-wide-fetch-items)
    - [Radio bindings](#radio-bindings)
  - [`XrrPda()` — the actor's knowledge \& record](#xrrpda--the-actors-knowledge--record)
    - [Knowledge grants](#knowledge-grants)
    - [Stats \& ranking](#stats--ranking)
    - [PDA contents](#pda-contents)
    - [Map markers](#map-markers)
  - [`XrrWorld()` — world state](#xrrworld--world-state)
    - [Interactables \& doors](#interactables--doors)
    - [Restrictors \& goodwill](#restrictors--goodwill)
    - [Weather, time, anomalies](#weather-time-anomalies)
    - [HUD \& effectors](#hud--effectors)
    - [Containers (boxes / corpses)](#containers-boxes--corpses)
    - [Per-object script store](#per-object-script-store)
    - [World m\_data sync](#world-m_data-sync)
    - [Stashes](#stashes)
    - [Mines](#mines)
    - [Sleep](#sleep)
    - [Mutant corpse loot](#mutant-corpse-loot)
  - [`map_marks` — map marks](#map_marks--map-marks)
  - [`sticky_pointers` — the engine's extra arrows](#sticky_pointers--the-engines-extra-arrows)
  - [Global free functions](#global-free-functions)
  - [Additions to engine classes](#additions-to-engine-classes)
  - [Script callbacks](#script-callbacks)
  - [Writing a mod against this API](#writing-a-mod-against-this-api)

---

## Changes since 1.5

What 1.6, not released yet, changes for a patch written against 1.5.

**Removed** — the call fails in 1.6:

| 1.5 | What to do instead |
| --- | --- |
| `XrrNet():SetGameLoaded(loaded)` | nothing — the engine takes the world live itself; read `XrrNet():IsGameLoaded()` or the `GameLoaded` global |

**Changed:** the `GameLoaded` global is written by the engine only, never by
Lua, and is read-only for mods; see [Conventions used throughout](#conventions-used-throughout).

**Added:** the `xrr_on_item_data_applied` script callback; see [Script callbacks](#script-callbacks).

## Changes since 1.4

What 1.5 changes for a patch written against 1.4.

**Removed** — the call fails in 1.5:

| 1.4 | What to do instead |
| --- | --- |
| `XrrMirrors():IsMirror(id)` | On a peer (`XrrPeering`) every stalker and monster is a mirror — test the class (`IsStalker` / `IsMonster`). Its other half, "is this a player avatar", is `XrrPlayers():IsPlayerDummy(id)`. See [`XrrMirrors()`](#xrrmirrors--mirror-npcs). |
| `XrrMirrors():IsMirrorOrCorpse(id)` | The same rule: on a peer a dead stalker or monster is the host's too. |
| `XrrAlife():PinShadow(se_id)` | `XrrAlife():CreateShadow(section, pos, lvid, gvid)` |
| `XrrWorld():BroadcastContainerContents(id, kind)` | nothing — a box's contents exist on peers at the host's ids and sync as items |
| `XrrPlayers():SpawnPeerProxy(...)`, `EmitJoinSyncTo(netid)` | nothing — the avatar spawn and the join snapshot run in C++ |
| global `OnTeleportApply(...)` (`xrr_patch_teleport.script`) | nothing — C++ moves the local actor when a teleport applies; no Lua runs (see [Teleport](#teleport)) |
| `XrrPda():SendPdaInfo(blob, len)` | nothing — a PDA's `info` reaches peers through item sync's `se_object` `info` key † |
| `XrrAlife():SendFactionSet(conn, community)` | `XrrAlife():SendFactionSetTo(netid_str, community)`; `XrrPlayers():PeerNetidByConn(conn)` maps a connection to its netid † |

**Deprecated** — still callable in 1.5, removed in 1.6. Each predicate returns
the value of its replacement and logs one line per script VM at its first call;
`SetClientCreateGate` does nothing and logs one line per game process:

| 1.4 | 1.5 | The warning |
| --- | --- | --- |
| `XrrIsHosted()` | `XrrHosting` | `[xrRazom] deprecated: XrrIsHosted() - use XrrHosting (caller <file>:<line>)` |
| `XrrIsHost()` | `XrrOwnsWorld` | `[xrRazom] deprecated: XrrIsHost() - use XrrOwnsWorld (caller <file>:<line>)` |
| `XrrIsClient()` | `XrrPeering` | `[xrRazom] deprecated: XrrIsClient() - use XrrPeering (caller <file>:<line>)` |
| `XrrNet():SetClientCreateGate(armed)` | nothing — the peer session arms the create gate | `[xrRazom] deprecated: XrrNet():SetClientCreateGate() does nothing - the peer session arms the create gate` |

The caller's file and line are filled in only when the game runs with `-dbg`;
otherwise they print as `?:?`. The new names are plain globals, not functions:
`XrrIsHost()` becomes `XrrOwnsWorld`, without the parentheses. See the
session predicates in [Conventions used throughout](#conventions-used-throughout).

**Changed:**

- `XrrPda():SendRouteOpened(map1, map2)` takes a third argument, `no_msg`
  (`bool`); a two-argument call fails.
- `XrrPlayers():SetPeerVar` refuses a peer's 33rd var on the peer too, so it
  never reads back a var the host would drop.
- `XrrWorld():SendUseIntent`'s `obj_id` is a `u32`.
- `alife():teleport_object` in a session goes through the host for a world
  fixture and is refused on a peer for a host-owned NPC or squad;
  `alife():register` of an already-registered object returns it unchanged;
  the new `alife():create_on_level` is gated like `create`. See
  [Additions to engine classes](#additions-to-engine-classes).
- `level.map_change_spot_hint` on the host reaches the peers (see
  [Map markers](#map-markers)).

**Added:**

| Where | What |
| --- | --- |
| [`XrrPlayers()`](#xrrplayers--peer-avatars--party) | `AvatarMoveState`, `PeerNickByNetid`, `PeerNickByConn`, `PeerNetidByConn`, `MyColor`, `SetWornLight` |
| [`XrrMirrors()`](#xrrmirrors--mirror-npcs) | the companion roster: `CompanionCount`, `CompanionIdAt`, `CompanionKnownCount` |
| [`XrrAlife()`](#xrralife--entities-tasks-quests) | `CreateShadow`, `IsTrackedSquad`, `SendFactionSetTo`, `GatherPartyItems`, `PeerRecordHolds` |
| [`XrrPda()`](#map-markers) | `RegisterMapSpot` — sync a mod's own map spot types |
| [`map_marks`](#map_marks--map-marks), [`sticky_pointers`](#sticky_pointers--the-engines-extra-arrows) | player map marks and the engine's extra arrows; mark icons and palette in `system.ltx` `[map_marks]` |
| [Global free functions](#global-free-functions) | the `XrrTickWnd` HUD window class |
| [Additions to engine classes](#additions-to-engine-classes) | `level.show_hold_progress(text, progress)` — the rescue's hold prompt and ring for a mod's own holds |
| [Extension hooks](#extension-hooks) | `xrr_squad_pda_shows(faction)`, a global you define to own the peer's squad-marker rule |
| [Script callbacks](#script-callbacks) | `xrr_on_peer_item_before_pickup`, `avatar_on_attach_vehicle`, `avatar_on_detach_vehicle`, `avatar_on_weapon_fired`, `on_map_mark_right_click`, `on_map_mark_menu_clicked` |
| Lua modules | `xrr_world_mdata.on_apply(key, fn)` ([World m_data sync](#world-m_data-sync)); `xrr_dialog_delegate.run_on_host` and `xrr_use_intent.register_linked_box` ([modding guide](modding_guide.md)); `xrr_patch_common.player_downed(id)` |

**Scripts removed:** `xrr_patch_quest_spawns.script` is gone, and so are
xrRazom's whole-file overrides of `tasks_pump_station_defense.script` and
`tasks_stash.script` — vanilla's files load again.

The engine's own Lua surface also grew with the upstream merges (monster
control on `game_object`, the minimap widget, `shader_bus`, …); those are
upstream's API, not xrRazom's, and are not listed here.

## Changes since 1.3

A patch written against 1.3 fails on these calls in 1.4: the method no longer
exists where it used to.

**Moved** — same name and arguments, new accessor:

| 1.3 | 1.4 |
| --- | --- |
| `XrrNet():SendAchievementEarned`, `IsApplyingRemoteAchievement`, `IsApplyingRemoteInfo`, `SendRouteOpened`, `SendEncyclopediaUnlocked`, `BlockInfoPortion` | `XrrPda():…` |
| `XrrAlife():SendStatIncrement`, `SendStatIncrementAll`, `SendRankingRequest`, `SendRankingResponse`, `SendPdaInfo`, `SendPdaStashReveal` | `XrrPda():…` |
| `XrrNet():SendTeleportAll`, `SendTeleportRequest`, `SetLocalStatsBlob`, `SetLocalConditionBlob` | `XrrPlayers():…` |
| `XrrNet():McmOverlayTag/Bool/Number/String`, `McmAuthoritySetBool/Number/String`, `McmAuthorityRemove`, `McmAuthorityFlush` | `XrrMcm():OverlayTag/…`, `AuthoritySet…`, `AuthorityRemove`, `AuthorityFlush` (the `Mcm` prefix is dropped) |

**Removed:**

| 1.3 | What to do instead |
| --- | --- |
| `XrrNet():SetNewsBroadcast(on)` | Host news is now **local by default**. Share a call's news with `xrr_with_news_broadcast(fn, ...)` or a whole script with `xrr_share_news_from(name)`; keep one local with `xrr_without_news_broadcast(fn, ...)`. See [Global free functions](#global-free-functions). |
| `XrrNet():SetClientCreateBypass(on)` | `XrrNet():SetPeerChainWindow(on)`, or per call `alife():xrr_create_direct(...)` |
| `XrrPlayers():SendPeerScreenMsg(...)` | `xrr_script_event.send(name, target, args)` — see the [modding guide](modding_guide.md#7-telling-another-players-machine-to-do-something-xrr_script_event) |
| `XrrWorld():SendDoorState(id, section)` | `XrrWorld():SendLogicSection(id, section)` |
| `XrrWorld():SendHudTimer(...)` | nothing — restrictor logic is host-driven and the peer draws the timer itself |
| `XrrWorld():MarkPlantedExplosive(id)` | nothing — explosives spawned at runtime replicate on their own |
| `XrrNet():IsJoinComplete()` | closest: `not XrrNet():JoinSettling()` (it also waits for the inventory restore) |
| `XrrNet():RequestNameChange(name)` | set the `xrr_player_name` console variable |
| `XrrPlayers():ReleasePeerProxy(netid)` | nothing — avatar teardown is automatic |

**Changed:** `XrrAlife():SendQuestReward` takes three arguments; the fourth,
`gw_blob`, is gone — faction goodwill now follows the host's own goodwill
changes. `xrr_peer_mdata.dump_keys` is gone; set the flag
`xrr_peer_mdata.dump_sends = true` to log the keys each send carries.

---

## Conventions used throughout

- **netid** — a peer's Steam64 identity. Always passed and returned as a
  **decimal string**, never a number: `lua_Number` is a double and truncates
  a real Steam64 (~57 bits) at the 53-bit mantissa boundary, silently
  corrupting the low bits. Any parameter named `netid` below is a string.
- **local id** — an engine object id (`obj:id()`), `u16`.
- **host id / server id** — an alife server-object id (`se_obj.id`).
  A mirrored NPC/item wears the *same* id on
  every machine, so "host id" and "local id" usually coincide; the exceptions
  are called out per method.
- **conn** — a raw `HSteamNetConnection` handle (`u32`) identifying one peer's
  connection. Handed to Lua by inbound host-side handlers (e.g.
  `OnQuestAccept`) and passed straight back to the matching `*Response` /
  `Send*` call. Not interchangeable with a netid.
- **blob** — an opaque serialized string produced and consumed by matching
  Lua code on both sides. `blob_len` must be the byte length (blobs may
  contain embedded zeros — do not rely on `#blob`).
- "**Host**" = the machine that started the session. "**Peer**" = a client.
  Host is also a player; it is not a dedicated server.
- **†** marks behaviour that has not been run in-game yet.

Session predicates (seeded in `xrr_core.script`, not in this file, and what
most patch scripts actually read). Five are plain globals xrRazom keeps
current — free to read on any hot path, never assign them:

```lua
XrrSessionActive  -- any session is up, hosting or joined
XrrHosting        -- this machine is hosting, with or without peers yet
XrrPeerCount      -- other players' avatars spawned on this machine (on the host: not the roster; a joining peer counts once its avatar spawns)
XrrPeering        -- this world is a peer's: its creatures are the host's, until the level unloads
XrrOwnsWorld      -- not XrrPeering: hosting, or solo
```

Two are functions:

```lua
XrrIsConnected()  -- a live link to a host exists: the test before sending a request
XrrWillHost()     -- hosting, or about to: the check for on_game_start
```

One more plain global, `GameLoaded`, is kept for mods that poll it; the engine
writes it and nothing else may. It is `true` from the moment the local actor's
world opens, before any `actor_on_first_update` listener runs, in a solo game
too, and `false` again from the moment the world starts unloading or the co-op
session ends. In a freshly loaded script VM it is `nil` or `false` until the
world opens, so test it as `rawget(_G, "GameLoaded") == true`.
`XrrNet():IsGameLoaded()` turns true later: once the scheduler pass that runs
those listeners has finished.

`XrrPeering` and `XrrIsConnected()` differ once a peer's link to its host is
gone (the host quit, crashed or ended the session): `XrrIsConnected()` is
false at once, while the loaded
world still holds the host's creatures until it unloads, so `XrrPeering` stays
true †. Decide the role with `XrrPeering`; decide whether a send can reach the
host with `XrrIsConnected()`. The old function names are deprecated aliases
([Changes since 1.4](#changes-since-14)).

The player-identity helpers — `XrrAnyPlayerWithin`, `XrrIsPlayerId`,
`XrrAvatarAwareCall`, `XrrPlayerIdentityCall` — live in
`xrr_patch_common.script` and are explained in the
[modding guide](modding_guide.md#4-making-a-mod-peer-aware).

---

## `XrrNet()` — session / connection

### Session state

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `IsHost()` | — | `bool` | True only while this machine hosts a live session. **False solo**, at the menu and on a peer — for "host or solo" use `XrrOwnsWorld`. |
| `IsPeering()` | — | `bool` | The live value behind the `XrrPeering` global. Read the global instead. |
| `IsListening()` | — | `bool` | Host socket is open — i.e. a session is actually up. |
| `IsConnected()` | — | `bool` | Peer-side: client connection is established. |
| `WillHost()` | — | `bool` | Install-time hosting predicate: `IsListening()`, or the `xrr_host_session` option is on and this machine is neither hosting nor joined yet. The socket opens off the actor's first update, so `IsListening()` is still `false` through `on_game_start` — this is the check for host-only setup that runs there. Undefined at the main menu. |
| `JoinSettling()` | — | `bool` | True while a just-joined peer is still settling: the world sync or the inventory restore hasn't finished. The actor is already alive in the level through both, so anything reading its inventory to decide something reads it empty — gate such checks on this. |
| `GetMySNETID()` | — | `string` | This machine's own netid (decimal string). |
| `GetNickName()` | — | `string` | Local player name. Authored in the `xrr_player_name` console variable; C++ owns assignment, so there is no setter here. A mid-session rename goes through that same console variable. |
| `PendingJoinFaction()` | — | `string` | Faction the host assigned this peer at join; `""` if none pending. |
| `HostEcoTier()` | — | `number` (u8) | Economy tier the host announced when this peer joined as a new character. |

### Starting / ending a session

Hosting has no Lua entry point at all: the engine tick picks Steam vs LAN and opens
the socket once the level is ready, off the `xrr_host_session` / `xrr_host_steam` /
`xrr_host_lan_port` console variables. Joining is the only side Lua starts.

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `Connect(input)` | `string` | `bool` | Join by direct IP. `input` is `"IP:PORT"` or `"IP/port=PORT"`; the port defaults to 27015, and an input without a `.` is ignored — a Steam join arrives through the Steam overlay, not this call. With a level loaded it opens no session: it starts a join trial (`session_lifecycle.md`, the main menu), which leaves the world only once the host accepts, and `IsConnected()` stays false until the menu takes the link over. Returns true once a join is under way: a session entered at the menu, or a trial started in a world; false for an input it ignores or a join it refused. May throw — the menu wraps it in `pcall`. A connect in flight at the menu makes `IsConnecting()` true. |
| `EndSession()` | — | — | Tear the session down. |
| `Update()` | — | — | Drives the manager tick the main menu runs: session service and the per-role steps that need no live world. Does nothing while a level is ready or in a frame the manager already ticked, and the engine already ticks it every frame in game and while the main menu is open, so a call is never needed. Do not call from gameplay code. |
| `IsGameLoaded()` | — | `bool` | True once the world is live: the engine sets it right after the scheduler pass that runs the local actor's first update, in a solo game too. False inside `actor_on_first_update` itself, and again from the moment the world starts unloading or the co-op session ends; a world that goes on solo after its session stays false until the next load. |
| `ConsumePendingAutoRejoin()` | — | `bool` | Read-and-clear edge: a rejoin was requested. |
| `IsConnecting()` | — | `bool` | A peer at the menu whose host has not answered yet (`SHOW_START`, or a returning peer's pre-game `LOAD_LEVEL`). Always false with a level loaded. The menu's "Connecting…" box mirrors it. |
| `CancelConnect()` | — | — | The connecting box's Cancel: ends the session only while `IsConnecting()` holds, and is otherwise ignored. |
| `SetPendingError(msg)` | `string` | — | Post an error for the menu watchdog to display. |
| `PendingError()` | — | `string` | Current pending error (`""` if none). May be a string-table token — translate it. |
| `ClearPendingError()` | — | — | |

### Settings

xrRazom's 21 player-facing options are **engine console variables**, not Lua
values: Settings → xrRazom Co-op edits 20 of them (`xrr_skip_mod_check` is
console-only) and `user.ltx` stores them. There is
nothing to push from Lua, and no `Set*` binding for any of them.

Read one from Lua at the point of use — `get_console_cmd(1, "xrr_chat_enable")`
for a bool, `get_console_cmd(0, "xrr_tag_duration")` for a number. Write one only
from a UI surface, with `exec_console_cmd("<cmd> on")` followed by
`exec_console_cmd("cfg_save")`.

| Method | Args | Notes |
| --- | --- | --- |
| `ResyncDifficulty()` | — | Re-push game difficulty to peers. |

### Cross-machine text (i18n)

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `PackI18nText(text)` | `string` | `string` | Host-side: decompile a *just-composed* string into locale-portable parts and hex-encode it with an `XRRI18N1:` marker. Call immediately after vanilla composed the string, before anything else is translated. |
| `UnpackI18nText(blob)` | `string` | `string` | Peer-side: rebuild in the local locale. **Anything without the marker passes through unchanged**, so it is safe to run over plain strings. |

Use this for any Lua-owned channel that ships composed player-facing text
(e.g. the task-offer preview table inside the quest-list blob).

### Extension hooks

| Method | Args | Notes |
| --- | --- | --- |
| `SetClientCreateGate(armed)` | `bool` | **Deprecated, does nothing** (see [Changes since 1.4](#changes-since-14)); removed in 1.6. The peer-side create gate is armed by the peer session itself, for as long as the peer is connected: Lua-facing `alife():create` / `alife():register` on a peer return `nil` — the host owns world spawning, and a peer-minted id can collide with the host's id space. A call that names the local actor as parent is exempt, for `create`, `create_ammo` and `register` alike (the peer owns its own inventory; those items sync like pickups). |
| `SetPeerChainWindow(on)` / `PeerChainWindow()` | `bool` / — | The peer-chain window: one scoped window around a dialog click that bypasses the create gate, forwards a host-owned `alife_release` instead of refusing it, and forwards the peer's field writes to container-held items. Open, `pcall` the chain, close — an error with the window open defeats all three for the session (see `run_peer_chain` in `xrr_patch_workshop.script`). Per-call alternative for a spawn alone: `alife():xrr_create_direct(...)`, the ungated alias of `create`. |
| `XrrMcmDeclare(prefix, authority)` | `string, "host"\|"local"` | **Mod extension point** (a Lua global, not a method — listed here because this is where you look for one). Declares an MCM subtree host-authored or peer-local. Full semantics and the three rules: [`XrrMcm()`](#xrrmcm--host-authored-mcm-settings). |
| `xrr_script_event.register(name, handler)` | `string, function` | **Mod extension point** (a Lua module, not a method — listed here because this is where you look for one). Registers a handler for a named cross-machine event sent with `SendScriptEvent` / `xrr_script_event.send`. See the [modding guide](modding_guide.md#7-telling-another-players-machine-to-do-something-xrr_script_event). |
| `xrr_squad_pda_shows(faction)` | `string` → `bool` | **Mod extension point** (a Lua global *you define*; the engine calls it). A peer draws non-warfare squad markers from the host's squad registry, by vanilla's `sim_squad_scripted:show()` PDA rule (PDA 2.0: own faction, PDA 3.1: not enemy). A mod that replaces that rule defines this global to answer for every PDA instead — it then decides alone, with or without a PDA. Every 500 ms the peer asks it once per faction that has such a squad on the peer's level; `faction` is the squad's community name. Monster and zombied squads never reach the registry, so it is never asked about them. An error hides that faction for the pass and is logged at most every 30 s. `xrr_patch_milspec_pda.script` defines it. |

---

## `XrrMcm()` — host-authored MCM settings

Third-party **MCM** settings are a separate story from the 21 above. While a
session is live, a declared set of MCM keys reads back the *host's* values on
every peer, the peer's own `axr_options.ltx` is never written, and the peer's MCM
panels covering those keys render locked with a note. Everything undeclared stays
fully peer-local. Nothing changes solo or on the host.

The substitution happens at MCM's storage boundary — one instance-scoped wrap
over `axr_main.config` — so it covers every consumer, `ui_mcm.get` and direct
`r_value` readers alike, and needs nothing from `ui_mcm` itself.

The set is **declared, not inferred**: whether a mod's setting is world-affecting
is invisible from outside the mod.

```lua
xrr_mcm_authority.declare("drx_da", "host")              -- whole subtree
xrr_mcm_authority.declare("drx_da/debug_mode", "local")  -- carve one key back out
XrrMcmDeclare("wpo", "host")                             -- global alias, same function
```

Longest matching prefix wins, and prefixes match whole slash components —
`drx_da` covers `drx_da/x` but never `drx_da_loadout/x`. Declare at module load;
a declaration made later re-collects on a debounce, and a late `"local"` tells
the peers, so their own value comes back. The global alias only exists once
`xrr_mcm_authority` has loaded; `xrr_mcm_authority.declare` always works, because
naming the module loads it.

Two rules override any declaration, and a third is on you:

- **`key_bind` options are never authored** — per-machine by nature. A keybind
  *modifier* stored as a radio option is not a `key_bind`, so carve it out
  yourself with `"local"` (the seed table has `fftd/gen/squad_tp_mod`).
- **`cmd`-backed options are never authored** — their value lives in the console
  and `user.ltx`, which this overlay must never touch.
- **Never declare a trigger `"host"`.** An MCM checkbox a mod resets to `false`
  after acting is a *command*, not a setting. This replicates values, and a value
  carries no "already consumed" edge: on a peer the mod's reset write is exactly
  what the store gate drops, so an authored `true` re-fires forever.
  `drx_da/delete_dynamic_anomalies` is the worked example — see the seed table in
  `xrr_mcm_authority.script`.

A peer needs no list of its own: the keys the host sends **are** its authored
set, which is what makes an asymmetric mod set harmless in both directions.

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `OverlayTag(path)` | `string` | `int` | `-1` when `path` is not host-authored right now; otherwise the stored kind (`0` bool, `1` number, `2` string). **This is the "is the host managing this?" predicate** — use it to grey your own UI. Only meaningful on a connected peer: on the host the map holds its own authored values, so it answers `≥ 0` for them there; gate the greying on `XrrIsConnected()`. |
| `OverlayBool(path)` | `string` | `bool` | Host's value, coerced from whatever kind was stored. `false` when not authored. |
| `OverlayNumber(path)` | `string` | `number` | Same, `0` when not authored. |
| `OverlayString(path)` | `string` | `string` | Same, `""` when not authored. |

Host-side authoring. `xrr_mcm_authority` drives these from its own tree walk at
`on_game_start` and from `mcm_option_change`; reach for them directly only to
author a value MCM does not own.

| Method | Args | Notes |
| --- | --- | --- |
| `AuthoritySetBool(path, v)` | `string, bool` | Upsert into the authored map. Nothing goes on the wire until `AuthorityFlush`. |
| `AuthoritySetNumber(path, v)` | `string, number` | `f64` on the wire — MCM numbers are Lua doubles and mods compare them literally. |
| `AuthoritySetString(path, v)` | `string, string` | |
| `AuthorityRemove(path)` | `string` | Un-declare one key; the peer reverts to its own value. |
| `AuthorityFlush()` | — | Send everything touched since the last call. Unchanged values are skipped, so a flush after a no-op costs nothing. Silently does nothing unless hosting a live session. |

The overlay is inert on a host and in solo play: the same map holds that
machine's *own* authored values there, and the wrap gates on `XrrIsConnected()`,
which is false. Do not remove that check if you copy the idiom — without it a
host would read its own settings back through the overlay and have every MCM
write dropped.

⚠ **Known gap:** the peer-side MCM panel lock disables **trackbars and
checkboxes only**. MCM never records its list, input and radio controls where
the lock can find them, so those stay editable on a locked panel and their
change silently reverts. Values are never wrong — the store gate, not the lock,
is the correctness mechanism — but the affordance lies.

---

## `XrrPlayers()` — peer avatars & party

### Identity / party list

Party-list indices are **1-based**, `1 .. GetPeerCount()`. On a peer the list
includes the host's avatar; on the host it is guests only. Index order is not
stable across rebuilds (the backing set is unordered) — treat it as valid
only for the duration of one UI build, and key persistent state on netid.

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `GetPeerCount()` | — | `number` | Number of peer avatars currently registered. |
| `GetPeerNetidAt(idx)` | `number` | `string` | Netid at index; `""` if out of range. |
| `GetPeerLocalIdAt(idx)` | `number` | `number` | The player's avatar entity id, the same on every machine; `0` if unresolved. |
| `GetPeerNicknameAt(idx)` | `number` | `string` | Read from the live avatar entity, so it works symmetrically on host and peer (a `peer_db` lookup would return empty on peers). |
| `GetPeerHealthAt(idx)` | `number` | `number` | 0.0–1.0; `0` if dead or unresolved. |
| `GetPeerOutfitAt(idx)` | `number` | `string` | Equipped outfit section; `""` when unknown (fall back to the faction portrait). |
| `GetPeerFactionAt(idx)` | `number` | `string` | Bare community for the faction marker. Host reads its authoritative `peer_db`; peers read the disguise-mirror community, keyed by netid so it survives the avatar going offline during a level transition. |
| `IsPeerHostAt(idx)` | `number` | `bool` | This entry is the session host (leader-star marker). Always `false` on the host itself. |
| `IsPeerWoundedAt(idx)` | `number` | `bool` | "Needs rescue" marker. Returns false if the peer's avatar exists and is dead. |
| `GetPeerFaction(nickname)` | `string` | `string` | Host-only: true faction from `peer_db`, keyed by nickname. `""` off the host. |
| `PeerNickByNetid(netid)` | `string` | `string` | Host: a connected peer's nickname — the key `GetPeerFaction`, `HasPeerData` and `…PeerVarOf` take — from its netid. Needs no live avatar. `""` when unknown. |
| `PeerNickByConn(conn)` | `number` | `string` | Host: the same, from an inbound handler's `conn`. |
| `PeerNetidByConn(conn)` | `number` | `string` | Host: the peer's netid (decimal string) from an inbound handler's `conn`; `"0"` when unknown †. |
| `HasPeerData(nickname)` | `string` | `bool` | Host-only: a `peer_db` record with a created character exists for this nickname. |
| `GetPeerLocalIdByConn(conn)` | `number` | `number` | Host-side: resolve an inbound handler's `conn` to the acting peer's avatar id. `0` if unresolved. Use this in host-side dialog-delegation handlers so relation changes aim at the *acting* peer rather than the host actor. |
| `PlayerDummyPeerNetid(host_id)` | `number` | `string` | Avatar entity id → owning peer's netid. `"0"` when the id is not an avatar. |
| `PeerAvatarId(netid)` | `string` | `number` | The reverse: a peer's avatar entity id, `-1` when that peer has no avatar. |
| `AvatarMoveState(id)` | `number` | `number` | That player's movement word (`mstate_real`) as it last arrived, for `IsMoveState(state, word)`; `0` for a non-avatar. Under `XrrPlayerIdentityCall`, `IsMoveState(state)` reads it on its own. |
| `IsPlayerDummy(id)` | `number` | `bool` | Is this object a peer avatar? Pass `obj:id()`. |
| `MyColor()` | — | `number` | This player's colour as ARGB, from [`map_marks.palette()`](#map_marks--map-marks). Solo and the host get the first entry; a peer gets `0` until the host's roster arrives. Every player keeps its colour across rejoins. |

### Where the players are

In the first three, "players" means the local actor plus every avatar, living
ones only. For the host-only "who is closest to this map point", see
[`NearestPlayerInRangeXZ`](#warfare).

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `AnyPlayerInside(zone_id)` | `number` | `bool` | **Host-only** (`false` elsewhere, solo included). Is any player inside this space restrictor? |
| `AllPlayersInside(zone_id)` | `number` | `bool` | **Host-only.** Is every player inside it? `false` when nobody is alive. |
| `NearestPlayerDistSqr(x, y, z)` | 3×`float` | `number` | Either side. Squared distance from the point to the nearest player; a huge number when nobody is alive. Backs the `XrrAnyPlayerWithin` global. |
| `AnyPeerBeyond(radius)` | `number` (float) | `bool` | Any peer avatar farther than `radius` from the local actor, living or not. Used to gate actions that require the party to be together. |

### Peer vars — persistent per-peer key→value store

Small mod state that survives a peer's rejoin and the host's save/load. On a
peer, `SetPeerVar` stores the value locally and reports it to the host, which
saves it and hands it back before the peer's next spawn — so it is already
readable when the rejoined peer polls it. Values are strings, and there is no
change callback: poll `GetPeerVar` where the value is used. On the host,
`Set/GetPeerVar` is session-only scratch (the host's own state belongs in its
pstor, which rides the savegame); use the `…Of(nickname, …)` pair to reach any
peer's store. Limits: key ≤ 64 chars, value ≤ 4096 bytes, 32 vars per peer.
A peer refuses its own 33rd var with a log line, so it never reads back a
var the host would drop; the host enforces the same cap.

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `SetPeerVar(key, value)` | `string, string` | — | Own vars. Empty `value` deletes the var. Oversized writes are refused with a log line. |
| `GetPeerVar(key)` | `string` | `string` | Own vars, local copy; `""` when unset. |
| `SetPeerVarOf(nickname, key, value)` | `3×string` | `bool` | **Host-only.** Write any peer's stored var, keyed by nickname like `GetPeerFaction`. Saved with the host's game; a *connected* peer gets it immediately, a disconnected one at its next spawn. Last writer wins — the peer's own `SetPeerVar` writes the same store, so pick distinct keys per consumer. `false` on bad args / unknown nickname / var cap. |
| `GetPeerVarOf(nickname, key)` | `2×string` | `string` | **Host-only** read of any peer's stored var; `""` when unset, off-host, or unknown nickname. |

Related: the **actor pstor** (`save_var(db.actor, …)`) **is split by
ownership**. Host-owned keys — task ids and their `_fetch` / `_fetch_count`
keys, anything ending in `_target_id`, six story literals and the `drx_sl_*` /
`drx_df_*_relations` families — come from the host, at join and with each task
update. **Every other key is per-player**: a peer's own values stand, reach the
host's PeerDb every 5 s (and at session end and level load), are written to
disk with the host's next save (the `<save>.xrr_peers` sidecar), and come back
at rejoin — so plain per-player pstor state needs no peer var. There is no
machine-local prefix for the actor pstor: a peer's `xrr_local_*` key travels to
the host's PeerDb like any other own key, and a host's key stays on the host
because only the host-owned families above ever go host → peer.

### Avatar lifecycle (internal)

| Method | Args | Notes |
| --- | --- | --- |
| `SendLoadLevel(netid, level, lvid, gvid, x, y, z, faction)` | `string, string, 2×number, 3×float, string` | Host: send a returning peer into a level. The peer's saved `peer_db` position takes precedence over the passed one when it is on the same level and resolves to a valid vertex. |
| `SendShowStart(netid, level, lvid, gvid, x, y, z, game_mode_flags, eco_tier)` | `string, string, 2×number, 3×float, 2×number(u8)` | Host: send a *new* peer its start location + session rules. |
| `SendCharacterSelect(faction, money, items_str)` | `string, number, string` | Peer → host: submit the new-game menu's faction + loadout. `items_str` is `"section:count,section:count,…"`, already ammo-expanded by the menu. Host builds the authoritative record and sends the peer into the level. |

### Peer → peer actions

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `SendGiveItem(target_netid, item_id)` | `string, number` | — | Hand one item to another player. |
| `SendGiftSection(target_netid, section, condition)` | `string, string, float` | — | **Host → one peer:** spawn `section` at `condition` into that player's inventory — the "gift leg" use-intent handlers answer a peer's pickup with (see `host_pickup` in `xrr_patch_hideout_furniture.script`). |
| `SendMoneyTransfer(target_netid, amount)` | `string, number` | `number` | Clamps to the local actor's balance, deducts and sends in one step. Returns the amount **actually** sent — `0` means refused (broke, bad target, no session). Pre-clamp to `db.actor:money()` in Lua so the value fits `u32`. |
| `SendChat(text)` | `string` | — | Co-op text chat. C++ owns the echo, transmission and overlay — there is no inbound Lua callback to write. |
| `SetChatInputOpen(open)` | `bool` | — | Tell C++ the chat input box is focused (suppresses game input binds). |
| `SendScriptEvent(target, name, args)` | `string, string, string` | `bool` | A named mod event to `""` (every other player), `"host"`, or a decimal netid. `true` when handed to the network; `false` with no session, for an empty name, a name over 64 bytes, args over 4096 bytes or a target that is no netid, and on the host for `"host"` or a peer that is not connected and live (a peer's targeted send is checked by the host instead). Not state — see the [modding guide](modding_guide.md#7-telling-another-players-machine-to-do-something-xrr_script_event); call through `xrr_script_event.send` rather than this directly. |

### Teleport

| Method | Args | Notes |
| --- | --- | --- |
| `SendTeleportAll(dx, dy, dz, heading, ox, oy, oz, gvid)` | 7×`float`, `int` | Host: teleport everyone. `dest` = `(dx,dy,dz)`, `origin` = `(ox,oy,oz)` (used with `xrr_teleport_radius` to pick who comes along), `gvid` = destination game-vertex id. **Pass `heading >= 9.0e9` to mean "no look direction"**. |
| `SendTeleportRequest(...)` | same | Peer: ask the host to run the same teleport. While the host's own `xrr_sync_teleport` is off only the requester moves; otherwise the host gates it on its own `xrr_teleport_radius`. |

The local actor is never moved by these calls directly — it moves when the
host's teleport arrives and passes the level, radius and dedup gate, which
moves it in C++ with ±0.5 m of jitter and logs `[xrRazom][tp] applied`. No Lua callback fires.

### Publishing this machine's own state

The local player reporting what only it can know, for the party to read back
through the peer queries above.

| Method | Args | Notes |
| --- | --- | --- |
| `SetLocalStatsBlob(blob)` | `string` | Publish this machine's serialized stats for the party. |
| `SetLocalConditionBlob(blob)` | `string` | Publish this machine's serialized actor-condition state. |
| `SetWornLight(id)` | `number` | The id of a lit item the player wears outside any inventory slot (e.g. a glowstick on a bracer); `65535` = none. Other players' copies of this avatar find the item in its inventory and show a shadowless point light on the left forearm, coloured and ranged from the item's `light_section`. Call it every few hundred ms with the current state, not only on change: the engine's copy resets with the session. † |

### Save / transition coordination

| Method | Args | Notes |
| --- | --- | --- |
| `SendPeerLoadLastSaveRequest()` | — | Peer asks the host to load its last save. |
| `SendTransitionPending()` | — | Call at the moment a level change is *accepted* (the `_G.ChangeLevel` wrap). Host → all peers; peer → host, which relays to the others and fades itself. |
| `ForceSendInventorySnapshot()` | — | Push a full inventory snapshot immediately instead of waiting for the next delta. |

(A peer's quicksave *request* has no Lua binding — the save console command
routes to the host from C++; the refusal, if any, comes back as the
`xrr:save_refused` script event.)

### Peer posture queries (for NPC-reaction logic)

Host NPCs evaluating greet / "lower your weapon" reactions against a peer
avatar need the *peer's* synced posture, not the host actor's.

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `IsProxySafemode(id)` | `number` | `bool` | Weapon lowered (the B key). |
| `IsProxyWeaponStrapped(id)` | `number` | `bool` | Weapon slung on the back. Needed because the avatar keeps the strapped weapon as its active item, so `active_item()` alone reports "weapon in hand". |

### Hits a peer deals

A peer's shot at a mirror runs the before-hit chain twice: on the peer against a
copy whose changes are discarded, then on the host for real, under the peer's
identity. These two carry a damage factor that only the peer can compute — its
belt, its skills — from the first run to the second. One key per consumer; the
[modding guide](modding_guide.md#48-when-a-peer-shoots-an-npc-hit-callbacks-and-declarehitscale)
has the full pattern.

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `DeclareHitScale(key, factor)` | `string, float` | — | Peer, inside a before-hit handler: record the factor your handler applied to this hit. Declaring a key twice in one hit multiplies; a hit carries at most four keys. Does nothing outside a peer's own hit on a mirror. |
| `RelayedHitScale(key)` | `string` | `number` | Host, at the same handler's place in the chain: the factor the peer declared under `key`. `1` outside a relayed peer hit, and for a key the peer did not declare. |

### Wounded / rescue

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `IsLocalWounded()` | — | `bool` | Local player is in the downed state. |
| `RescueKeyDown()` | — | `bool` | Rescue key currently held (poll from a key callback). |
| `RescueKeyUp()` | — | — | Notify release. |
| `GetRescueHoldMs()` | — | `number` | Native rescue hold duration in milliseconds. |
| `RequestScriptedRescue(player, rescuer_name)` | `string, string` | `bool` | Host with at least one active peer. Pass `"local"` or a decimal netid from `GetPeerNetidAt` and a name of 1–120 bytes in game text encoding. A local `true` means the rescue completed. For a peer it means the host sent the request. The casualty checks that rescue is enabled and they are still down and alive. |
| `RescueEnabled()` | — | `bool` | Session rule `xrr_rescue`: the host's value on a connected peer, the local setting otherwise. Off = no wounded state, lethal hits kill. |
| `RescueNeedsMedkit()` | — | `bool` | Session rule `xrr_rescue_medkit`, resolved the same way. Off = a rescue spends and applies no medkit. |

The rescued machine fires the `xrr_on_actor_revived` script callback once the
local player is back up inside the session. Args `(reason, medkit_section[, rescuer_name])`:
reason `0` = rescued by a teammate (section = the medkit the rescuer spent, its
engine effect already applied; `""` when the rescue used no medkit), `1` =
self-recovery (section `""`). A scripted rescue passes `(0, "", rescuer_name)`.
Player-to-player rescues and self-recovery pass two arguments.

All machines receive `xrr_on_player_wounded_changed(netid, wounded, reason)` for a
local transition or a reliable remote edge. The netid is a decimal string.
On entry, `wounded` is true and `reason` is nil. On exit it is false and the
reason is 0 (rescued), 1 (self-recovered), 2 (died), or 3 (state dropped).
The host also reports reason 3 when a peer recorded as wounded disconnects.
Remote ENTER can arrive before the first wounded `PLAYER_STATE` sample, so
`RequestScriptedRescue` can return false until `IsPeerWoundedAt(i)` is true.
After a level change, a repeated ENTER means the player is still down.
Read `IsLocalWounded()` / `IsPeerWoundedAt(i)` for initial state when joining.
Cancel the casualty's outstanding assignment on exit.

A mod that keeps its own lethal health state and resets it only on vanilla
death gets its reset in `xrr_on_actor_revived` (`xrr_patch_bhs`, `xrr_patch_arszi_psy`). The revived callback
does not fire when the player dies, or when the session ends while they are down.

### Disguise

The suspicion evaluator itself is C++ and host-authoritative. Lua's job is to
report the peer's inputs, push the tuning read out of MCM / `plugins\disguise.ltx`,
and read the resulting meter for the vanilla bar.

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `ReportDisguise(community, is_disguised)` | `string, bool` | — | Peer: the `gameplay_disguise` community changed. Relayed to the host, which re-applies it to this peer's avatar. No-op on host / off a session. |
| `ReportFactionChange(community)` | `string` | — | Peer: **permanent** true-faction change (host persists it). Peer-only. |
| `ReportDisguiseInput(item_factor, spike)` | `number, number` (u8) | — | Peer → host suspicion inputs. |
| `DisguiseSuspicion()` | — | `number` | Peer: the host-computed suspicion meter for this player's avatar. |
| `SetDisguiseCfg(break_point, usual_mem, enemy_mem, memory_multi)` | 4×`float` | — | Arms the C++ evaluator. Push on the first host tick and on any option change. |
| `SetDisguiseFactors(dist_en, dist_f, stay_en, stay_f, speed_en, speed_f)` | `bool,float,bool,float,bool,float` | — | Per-factor enable + weight. |
| `SetDisguiseAwareness(a0, a1, a2, a3, a4, a5)` | 6×`float` | — | Awareness curve. |
| `BroadcastMyDisguise(community)` | `string` | — | Host: publish its own disguise community so peers' local copy of the host shows the disguise faction. Cosmetic, multi-peer only. |

### Warfare

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `NearestPlayerInRangeXZ(x, z, max_dist)` | 3×`float` | `string` | Host-only. Nearest living player within `max_dist` (horizontal XZ) of `(x,z)`: `""` = none, `"host"` = the host actor, otherwise a decimal netid. Lets a peer standing on an unowned base trigger and sustain a capture the same way the host actor does. |

### Animations

| Method | Args | Notes |
| --- | --- | --- |
| `SendPeerAnim(motion, duration, sound)` | `string, float, string` | Broadcast a torso animation played by the local player. |
| `SendPeerAnimItem(motion, duration, sound, item)` | `string, float, string, string` | Same, with an item section shown in hands. |
| `SendPeerAnimLoopItem(motion, duration, sound, item)` | `string, float, string, string` | Looping variant. |
| `SendPeerGesture(base, edge)` | `string, number` | A phased gesture by motion base name. `edge`: `0` enter, `1` confirm, `2` exit; anything else is refused with a log line. |
| `PlayEmote(base, sound)` | `string, string` | Internal: the gesture wheel's pick. Plays the gesture on the local player in third person and on their avatars; ignored where an emote may not start. `sound` may be `""`. |
| `NoteVetoedUse(section)` | `string` | Internal: xrRazom's `CInventory__eat` wrap reports an item use that was refused, for the avatar's use animation. |

---

## `XrrMirrors()` — mirror NPCs

A **mirror** is a peer-side clone of an NPC that lives online on the host. It
wears the host's id. On a peer (`XrrPeering` is true) every stalker and
monster object is a mirror, alive or dead, so there is no per-object test. A
player avatar is identified with `XrrPlayers():IsPlayerDummy(obj:id())`.

Mirrors run no AI. Do not attach scheme logic to them. Script health writes to a
mirror or a mirror corpse are ignored — the host streams that health.

The accessor itself carries the co-op companion roster:

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `CompanionCount()` | — | `number` | Takes a fresh snapshot of the companions whose mirror is live and returns its size. |
| `CompanionIdAt(index)` | `number` | `number` (u16) | **0-based** index into the snapshot the last `CompanionCount()` took (the party list is 1-based); `65535` out of range. |
| `CompanionKnownCount()` | — | `number` | Every companion this peer knows of that is not a dead mirror — offline ones included. |

---

## `XrrAlife()` — entities, tasks, quests

### Entity lifecycle & id resolution

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `RequestEntityDespawn(se_id)` | `number` (u16) | — | Ask the host to release a server entity. Peers must never call `alife():release()` on an online object directly. |
| `GetLocalItemIDByHostID(host_id)` | `number` | `number` (u16) | Ids are shared now, so this is really a **presence** test: returns `host_id` when this machine has the object (online or in alife), and `65535` when it does not. Callers branch on that. |
| `StashHostId(id)` | `number` | `number` | Peer-side membership test for a deployed stash anchor (sleeping bag / tent bed): returns `id` unchanged when it is a tracked anchor, `0` otherwise. Anchors wear the host's id like everything else; gate a pack-up despawn request on this. |
| `SquadAnchor(host_id)` | `number` | `number` (u16) | Peer-side: squad srv id (or its commander's srv id) → a local anchor to hang a task marker on — the commander's mirror, or an on-demand invisible beacon. `65535` when not a registry squad. Also stamps a task-reference time so the beacon stays alive while a task rides it. |
| `HostIdIsSquad(host_id)` | `number` | `bool` | Host-side: is this srv id a tracked squad (or its commander)? Gates the task-drift re-broadcast. |
| `IsTrackedSquad(squad_id)` | `number(u16)` | `bool` | Peer-side: true while the squad registry holds this squad srv id. |
| `CreateShadow(section, pos, lvid, gvid)` | `string`, `vector`, `number`, `number` | `number` (u16; 65535 = failed) | Creates a peer-local task shadow (a map-spot-only record of the target's section, any class): never online, never saved, and never read as the host's, from before its registration callbacks run. |
| `SetItemCondition(item_id, condition)` | `number(u16), float` | `bool` | Host: write a world item's condition onto its server entity (and the live object, when there is one). The engine gives Lua no setter for an *offline* item, which is why `game_setup` parks its roll until pickup. Peers that already have the item receive the change; one still queued for them carries it in its spawn. Clamped to 0–1. `false` on a peer, or when the id is not an alife item. The entity is not the whole truth for condition — the vanilla binder tables (`bind_item.item_condition`, `item_device.dev_condition`) restore over it on the binder's first update, so write those too (see `bake` in `xrr_patch_game_setup.script`). |
| `SetAmmoCount(item_id, count)` | `number(u16), number(u16)` | `bool` | Same, for an ammo box's round count. No binder table shadows this one. |

### Tasks

| Method | Args | Notes |
| --- | --- | --- |
| `SendGetTask(task, giver_id, stage, target_id, title, descr)` | `string, number, number(u16), number, 2×string` | Announce a task pickup to the party. `title`/`descr` are the host's rendered task text — peers display them instead of re-running the title/description functors against state they don't have. |
| `SendForcedTaskState(task_id, state)` | `string, number(u8)` | Force a task's state across the party: `1` = failed, `2` = completed, `3` = cancelled by the actor (failed, with the cancelled flag). |
| `SendTaskEnemySpot(task_id, show, squad_srv_id)` | `string, bool, number` | Host: the assault-task "Unknown enemy" red spot. Send on the edge, then keep alive with a ~5 s repeat while shown. |
| `SetPeerDialogActive(on)` | `bool` | Arm alongside a temporary NPC dialog entry so the vanilla task generators' `db.actor:is_talking()` guard agrees with the peer-dialog shim it guards. |
| `SetNpcFlags(npc_id, talkable, trader)` | `number(u16), bool, bool` | Host: feed the per-NPC capability bits `xrr_patch_meet` re-evaluates on the vanilla usability cadence — "may peers talk to this NPC" (xr_meet's `use` condlist against the nearest peer avatar) and "the NPC's logic declares a `trade` line". C++ dedupes and broadcasts the flips. |
| `IsNpcTrader(npc_id)` | `number(u16)` | Peer: returns the replicated trader bit (`bool`). A mirror runs no xr_logic, so vanilla's `utils_obj.is_trader` cannot see the trade line itself — the patch in `xrr_patch_client` consults this first. |
| `OnTradeUiOpened()` | — | The trade window appeared (`ActorMenu_on_mode_changed`, mode 2). Tells C++ a trade lock now has a window behind it, so the watchdog stops counting. |
| `OnTradeUiClosed()` | — | The actor menu closed (mode 0). Releases the NPC interaction lock only if this machine took it to open trade with no dialog behind it **and** a window had actually opened; a dialog's lock is left alone, and so is one whose window is still in flight. |

### Quest delegation (peer talks to an NPC that lives on the host)

The flow is: peer asks for the giver's quest list → host composes it and
answers → peer accepts one → host runs the vanilla accept and pushes the
reward.

| Method | Args | Notes |
| --- | --- | --- |
| `SendQuestListRequest(npc_host_id)` | `number` | Peer → host. |
| `SendQuestListResponse(conn, npc_host_id, blob)` | `number, number, string` | Host → the requesting peer. Length is taken from the C string, so the blob must not contain embedded zeros. Pack any player-facing text inside it with `XrrNet():PackI18nText`. |
| `SendQuestAccept(task_id, npc_host_id)` | `string, number` | Peer → host. |
| `SendQuestAcceptFetch(task_id, npc_host_id, fetch_sec, fetch_count)` | `string, number, string, number` | Same, but carries the peer's randomly-chosen fetch item so the host adopts it instead of re-rolling — both journals then agree on the item. |
| `SendQuestSkip(npc_host_id)` | `number` | Peer declined. |
| `SendQuestReward(task_id, money, items_blob)` | `string, number(s32), string` | Host → party: money and items. Goodwill is not part of it — faction goodwill follows the host's own changes. (1.3 took a fourth `gw_blob` argument.) |
| `SendFactionSetTo(netid_str, community)` | `string, string` | Host commands **one** peer (by netid) to change its true faction locally. Goes to the peer's current connection; dropped with a log if it is not connected. Used by the DRX cf-task redirect so the host's own actor stays unchanged. Host-only †. |

### Party-wide fetch items

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `PartyItemCount(section)` | `string` | `number` | **Host-only** (returns `0` elsewhere). Sum of all connected peers' holdings of `section`, read straight from the host's copy of each peer's inventory — quest items included. **Unit matches vanilla:** *uses* for a multi-use section, *instances* otherwise. Counting instances would under-report every multi-use section — the vanilla medkits (`[booster_multi]`, `max_uses = 2`), for one. |
| `ConsumePartyItems(section, count)` | `string, number(u16)` | — | Host: distribute a turn-in's remaining consume across the party after the host removed its own share. Removes by entity id, so each removal reaches its owner unambiguously. |
| `GatherPartyItems(section, count)` | `string, number` | `number` (u16) | **Host-only.** Move at least `count` units of `section` from the connected peers into the host actor — uses for a multi-use section; the last item moves whole, so it can overshoot. Returns the units moved, `0` off the host. |
| `PeerRecordHolds(item_id, section)` | `number(u16), string` | `bool` | **Host-only.** Some peer's stored record, connected or not, holds this item id with this section. |
| `ArmQuestConsume()` | — | — | Host: open the quest-consume window immediately before running a task's `on_complete` effects. Needed because most quest families remove their item by id from inside vanilla Lua — xrRazom never sees the id, only the moment. Self-closing; there is deliberately no `close()`. |

### Radio bindings

| Method | Args | Notes |
| --- | --- | --- |
| `SendRfBind(blob, blob_len)` | `string, number` | Radio-frequency bindings. |

---

## `XrrPda()` — the actor's knowledge & record

Everything the actor is *granted* — once — and everything the PDA records about
it. Two shapes share this accessor because they share a hazard: a grant applied
from the wire must not be re-broadcast by the same hook that broadcasts a local
one, which is what the two `IsApplyingRemote*` predicates are for.

### Knowledge grants

"I gained X locally, replicate it" one-shots. None of them need a reflexive
guard on the caller side — the inbound apply path calls the saved vanilla
original, never the wrapper that calls these.

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `SendAchievementEarned(name)` | `string` | — | Call from `actor_on_achievement_earned` after vanilla applied its own rewards. |
| `IsApplyingRemoteAchievement()` | — | `bool` | True inside the remote-apply scope. Guard your own achievement hooks with this to avoid re-broadcasting. |
| `IsApplyingRemoteInfo()` | — | `bool` | True while a *synced* info portion is being applied to the local actor. Lets `actor_on_info_callback` distinguish an info this client originated (local dialog/action) from one received over the wire — used to attribute restrictor-given quest items to the player who actually triggered them. |
| `SendRouteOpened(map1, map2, no_msg)` | `string, string, bool` | — | Route discovery — call after the route was applied locally. `no_msg = true` keeps the peers' route news silent. |
| `SendEncyclopediaUnlocked(section)` | `string` | — | Call after the vanilla `unlock_note`/`unlock_article` original returned true. |
| `BlockInfoPortion(name)` | `string` | — | **Mod extension point.** Adds `name` to the info-portion send filter, so giving/disabling it locally is *not* replicated to other players. Use for infos that are per-player state masquerading as world state (personal UI flags, per-actor gates). xrRazom ships its own built-in blocked list — this API exists for mods to extend it. |
| `IsLocalInfoPortion(name)` | `string` | `bool` | True when `name` never leaves this machine: the built-in list, the `ui_` prefix, or a `BlockInfoPortion` entry. |

### Stats & ranking

| Method | Args | Notes |
| --- | --- | --- |
| `SendStatIncrement(netid, key, count, rank, rep)` | `string, string, number(u8), number(s16), number(s16)` | Credit a statistic to one specific player (e.g. route a mutant kill to whoever actually killed it). |
| `SendStatIncrementAll(key, count, rank, rep)` | `string, number(u8), 2×number(s16)` | Party-wide variant. |
| `SendRankingRequest(actor_rank)` | `number` | Peer → host. |
| `SendRankingResponse(conn, blob, blob_len)` | `number, string, number` | Host → one peer. |

### PDA contents

| Method | Args | Notes |
| --- | --- | --- |
| `SendPdaStashReveal(box_id, hint)` | `number, string` | Peer → host. The host rolls the stash, rarity included, and its marker reaches the party's maps. |

### Map markers

The host's `level.map_add_object_spot` / `_ser`, `map_remove_object_spot` and
`map_change_spot_hint` reach the peers for every spot type in a synced family;
any other type stays on the host. Hint edits travel for the object and stash
families, rebuilt in each peer's language. `circle_*` and `primary_object` are
the exception: the peer builds those hints itself. NPC markers carry no hint.
`map_remove_all_object_spots` is not synced.

| Method | Args | Notes |
| --- | --- | --- |
| `RegisterMapSpot(spot_type, family)` | `string, string` | **Mod extension point.** Adds a mod's own spot type to a family. Call it in `on_game_start` on every machine; registering the same type again is a no-op. `family`: `"object"` — shown on the same object id on the peer, so only for objects the peer already holds when the add arrives; `"npc"` — waits until the NPC's mirror is online, gives up after 30 s; `"stash"` — a box: the peer links its copy, or creates one at the host's id until the box itself arrives. An unknown family is refused with a log line. |

---

## `XrrWorld()` — world state

### Interactables & doors

| Method | Args | Notes |
| --- | --- | --- |
| `SendInteract(obj_id, type, state)` | `number(u16), number(u8), bool` | Toggle a shared interactable. `type`: `0` = campfire, `2` = button (`1` is unused; doors go through `SendLogicSection`). |
| `SendUseIntent(verb, obj_id, state, args)` | `string, number(u32), number(u8), string` | Peer → host: the use-intent envelope. Don't call it raw — go through `xrr_use_intent.request` / `.register`, which add resolve-or-request, in-flight dedup and timeouts on top. |
| `SendLogicSection(obj_id, section)` | `number(u16), string` | An object's active `xr_logic` section. Doors: any machine. Restrictors: host only — the host refuses one sent by a peer. |
| `SendRadioChannelState(channel, kind, name)` | `2×number(u8), string` | Host → party: what a radio channel is playing. `xrr_patch_radio_fm.script` owns the channel/kind vocabulary. |

### Restrictors & goodwill

Space-restrictor logic is host-driven: the host switches restrictors against
every player and replicates the section, and a peer never evaluates a
replicated restrictor itself. Effects that act on "the actor" reach the players
a restrictor fired for through `xrr_patch_restrictor_logic`; a mod adds its own
with `xrr_patch_restrictor_logic.register_effect(name, mode)` at file scope —
see the [modding guide](modding_guide.md#49-cutscenes-and-restrictor-effects-register_effect).

| Method | Args | Notes |
| --- | --- | --- |
| `SendRestrictorEffect(target_avatar, restrictor_id, effect, args)` | `number(u16), number(u16), number(u8), string` | Host → one peer by avatar id, or `65535` for every peer. Internal to `xrr_patch_restrictor_logic`, which owns the `effect` codes — use `register_effect`, not this. |
| `SendRestrictorEffectTo(netid, restrictor_id, effect, args)` | `string, number(u16), number(u8), string` | Same, to one peer by netid (a joining peer has no avatar yet). Internal. |
| `BeginOwnGoodwill()` / `EndOwnGoodwill()` | — | Scope: community-goodwill changes toward the player inside it are that player's own and are not shared with the party. Nests; always pair them, with the wrapped call in `pcall` (see `xrr_patch_killing_friends.script`). |

### Weather, time, anomalies

| Method | Args | Notes |
| --- | --- | --- |
| `SendWeatherChanged(changed)` | `bool` | Re-push weather state. |
| `SendEmissionPsy(is_psy, active, y, mo, d, h, mi, s, delta, ay, amo, ad, ah, ami, as)` | `2×bool, 6×number, number, 6×number` | Emission / psi-storm state: the running event's start timestamp, then the schedule for the *next* one — `delta` (the countdown drawn by the manager) plus the `last_surge_time` / `last_psi_storm_time` anchor it counts from. Anchor year `0` = no schedule. |
| `SendAnomalyZonesSync()` | — | Broadcast the full anomaly-zone set. |
| `SendArtifactPathsSync()` | — | Broadcast artifact spawn paths. |
| `SendPulseAnomaly(level, x, y, z)` | `string, 3×float` | One-shot anomaly pulse. |

### HUD & effectors

| Method | Args | Notes |
| --- | --- | --- |
| `SendWorldEffector(kind, name, id, loop, param)` | `number(u8), string, number(u16), number(u8), float` | Post-process / camera / sound / particle effects. `kind`: `0` stop-cam, `1` cam, `2` add pp, `3` remove pp, `4` add complex, `5` remove complex, `6` sound, `7` particle, `8` set pp factor. `loop` is `0`/`1`. The C++ relay is kind-agnostic — it forwards the tuple to the `OnWorldEffector` Lua handler in `xrr_patch_effects.script`, which owns the meaning. Peers apply relayed effectors in a separate id space so they cannot collide with peer-local handles. A mod patch calls `xrr_patch_effects.relay_sound` / `relay_cam` / `relay_stop_cam` rather than this. The host relays an add once per id; for a non-looped pp or camera effector that dedup entry expires after the effector's length, so a re-add reaches peers again, and the tables reset at session end †. |

### Containers (boxes / corpses)

Peer-side container edits are **request/echo with no local prediction** — the
host's authoritative result states the outcome as fact.

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `RequestContainerContents(id, kind)` | `number(u16), number(u8)` | — | Peer → host on open. `kind`: `0` = box, `1` = corpse. Self-gates (session active, not host) and debounces on the synced-container TTL. A `use` (the key or `obj:use(db.actor)`) already sends it from C++; call it only for a box your own UI opens without `use`, including one opened by raising `physic_object_on_use_callback` yourself. |
| `SendContainerDetach(cont_id, wpn_id, typ)` | `number, number, number(u8)` | — | Peer → host: detach an addon from a weapon inside a container. `typ`: `0` scope, `1` silencer, `2` grenade launcher. |
| `SendContainerUnload(cont_id, wpn_id)` | `number, number` | — | Peer → host: unload a weapon inside a container. |
| `SendContainerDisassemble(cont_id, item_id, tool_section)` | `number, number, string` | — | Peer → host: disassemble inside a container. The peer's local half is tool wear + statistic + animation only; the parts arrive via the host's facts. |
| `IsItemIntentPending(id)` | `number` | `bool` | `true` while an item action routed to the host has no answer yet. Veto the click on `true`; there is no container analogue of the ground-item feel-deny, so this is it. |

### Per-object script store

| Method | Args | Notes |
| --- | --- | --- |
| `MarkSeObjectDirty(id)` | `number` | A server object's Lua store (`se_save_var`) changed — queue it for sync. Self-gates off-session; C++ routes the write to the channel owning the entity's class and holds the coalescing/change gates. Normally never called by hand: the `_G.se_save_var` wrap in `xrr_patch_se_store.script` already marks every write. |
| `BeginSeApply()` / `EndSeApply()` | — | Scope: `MarkSeObjectDirty` is a no-op inside it, as while C++ stores another machine's item data. Nests. Internal to `xrr_item_mdata.script`, which announces the `xrr_on_item_data_applied` notices it held until its prime inside it. |

### World m_data sync

A separate channel from the per-object store above: it copies selected keys
out of the host's global `m_data` table to peers, which never save and so
would otherwise read that table empty. The manifest in
`xrr_world_mdata.script` bounds which keys travel; the host rotates one
manifest key out every 5 s on its own.

| Method | Args | Notes |
| --- | --- | --- |
| `TouchWorldMData(key)` | `string` | Host: broadcast one manifest key's current value now instead of waiting for its rotation slot. Diffs against the same cache the rotation uses, so a touch that changed nothing sends nothing. `key` must be in `xrr_world_mdata.manifest` — an unlisted key is refused with a log line. Self-gates off-host and with no peers connected. |

Peer side, `xrr_world_mdata.on_apply(key, fn)` (a module function, not a
method) calls `fn(value)` right after a broadcast replaces `key`; `value` is
`nil` when the host dropped it. One function per key, the last registration
wins. It is for a mod that copies its key into module state only in
`load_state`: that copy would stay stale, and the mod's next `save_state` would
write it back over the mirrored value. See the
[modding guide](modding_guide.md#56-world-registries-in-m_data-the-world-manifest).

### Stashes

| Method | Args | Notes |
| --- | --- | --- |
| `SendPeerStashDeploy(section, x, y, z, lvid, gvid, hint, spot_type, item_section)` | `string, 3×float, number, number(u16), 3×string` | Peer deployed a stash / sleeping bag / tent. |
| `SendPeerStashCleaned(host_id)` | `number` | Peer emptied a treasure stash — removes the map spot party-wide. |

### Mines

| Method | Args | Notes |
| --- | --- | --- |
| `SendPeerMinePlant(section, mode, delay, x, y, z, lvid, gvid)` | `string, 2×number(u8), 3×float, number, number(u16)` | Peer → host: plant request. Trigger + explosion are host-authoritative (peers replay the host's explosion). |

### Sleep

| Method | Args | Notes |
| --- | --- | --- |
| `SendSleepRequest(hours)` | `number(u8)` | Peer → host; does nothing on the host. The call itself checks no distance — xrRazom's own caller first vetoes the sleep unless every player is within 4 m (`xrr_group_action.veto_if_ungathered`). |
| `BroadcastSleepBegin(hours)` | `number(u8)` | Host → party: the time skip is happening now. |
| `ArmTimeForward(reason)` / `DisarmTimeForward()` | `number(u8)` / — | Wrap a call whose time cost should advance the shared clock: the peer's next blocked jump is sent to the host as a time-skip request with `reason`, instead of dropped. `reason` is `1` (travel) or `2` (waiting); the host refuses any other value. Inert on host/solo. Disarm from a path the wrapped call cannot skip — the latch survives a throw. |

The host fires the `xrr_on_time_advanced` script callback — args `(minutes, reason)` — once per peer time skip it applies, after its own emission latches. A patch that owes the party something for its reason registers there rather than being called by name.

### Mutant corpse loot

Host-authoritative virtual loot — a mutant corpse has no real inventory.

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `SendMutantLootRequest(corpse_id)` | `number` | `bool` | Peer: ask to loot. `false` = refused / not applicable. |
| `SendMutantLootClose(corpse_id, more_loot)` | `number, bool` | — | Peer: finished; report whether anything is left. |
| `SendMutantLootedEdge(host_corpse_id, looted)` | `number, bool` | — | Host → party: the corpse's looted flag flipped. |

---

## `map_marks` — map marks

Player-placed marks on the PDA map and minimap. This is an engine module, not an
xrRazom accessor: it works the same solo. The board is saved with the game
(`m_data.map_marks`; an empty board writes nothing). The player follows at most one
target, a mark or an a-life object, and its arrow replaces the active task's.

In a co-op session the host owns the board. On a peer, `add`, `change` and
`remove` send a request and change nothing locally; the result arrives with the
host's answer, on every machine at once. All marks are shared, any player can
edit any mark, and the owner stays the player who placed it.

| Function | Args | Returns | Notes |
| --- | --- | --- | --- |
| `map_marks.add(level, pos, icon, text, argb)` | `string, vector, number, string, number` | `number` | The new id. `0` = refused: 256 marks already, `icon` not below `#map_marks.icons()`, empty `level`, non-finite `pos`. On a session peer `4294967295`: requested, the id comes with the host's answer. Text is cut at 64 bytes; text equal to a string-table id shows its translation. The alpha of `argb` is not used. |
| `map_marks.change(id, icon, text, argb)` | `number, number, string, number` | `bool` | `false` for an unknown id or icon. Position and level stay. |
| `map_marks.remove(id)` | `number` | `bool` | `false` for an unknown id. |
| `map_marks.select(id)` | `number` | — | Follow a mark; `0` stops following anything, an object included. Per player, never sent. Clicking a task, or the active task changing, stops it. |
| `map_marks.selected()` | — | `number` | The followed mark, `0` if none (also while an object is followed). |
| `map_marks.select_object(id)` | `number` | `bool` | Follow an a-life object (a smart terrain, a stash, a level changer) through its own spot and arrow, instead of a mark. `false` when no a-life object has that id, or it is a creature, trader or squad (a peer holds those only while the host has them online). `0` stops, as `select(0)`. The follow stops when the object leaves a-life, or when its last map spot is removed (a looted stash). |
| `map_marks.selected_object()` | — | `number` | The followed object id, `0` if none. |
| `map_marks.takes_arrow()` | — | `bool` | `true` when the followed target's arrow replaces the active task's right now: the mark is on this level, or on a level a route reaches; a followed object always routes. A mod with its own navigation tests this, not `selected() ~= 0`. |
| `map_marks.travel_point(id)` | `number` | `table` or `nil` | Where travel to mark `id` lands: `{ pos, lvid, gvid }`. On the current level, the mark's AI node when it stands over one; otherwise the nearest game vertex on its level. `nil` for an unknown id or a level with no game vertex. |
| `map_marks.get(id)` | `number` | `table` or `nil` | `{ id, level, pos, icon, text, owner, argb, selected }`. `owner` is a netid string; `"0"` is the host, or solo. |
| `map_marks.list()` | — | `table` | Every mark, as `get` returns them. |
| `map_marks.palette()` | — | `table` | The ARGB colours marks and players use. |
| `map_marks.icons()` | — | `table` | `{ spot, texture }` per icon, in index order: `spot` is the map spot type, `texture` the dialog's. |

Icons and palette come from `system.ltx` `[map_marks]` (shipped in
`mod_system_xrr_map_marks.ltx`): `spots` and `textures` are parallel lists, `palette` is
`RRGGBB` colours, the first the host's. The defaults are icons `0` pin, `1` danger,
`2` stash, `3` camp, `4` target and six colours. To add an icon, define its spot type in
the map-spot XML and append it to both lists with a DLTX `![map_marks]` override. Append
only: marks save their icon's index and players their colour's, so a reorder repaints
saved marks and players, and a removed icon drops its marks on load. Every player in a
session needs the same section; the join's config fingerprint enforces that. Marks and co-op pings
are *point spots*: map spots with no object behind them (object id `65535`). They
raise no `actor_map_location_added`, `level.map_get_object_spots_by_id` does not
list them, and `level.map_remove_all_object_spots(65535)` does not touch them. A mod
that collects map spots by object id needs `map_marks.list()` to see marks.

---

## `sticky_pointers` — the engine's extra arrows

The arrows the engine draws besides the active task's: the followed map mark,
co-op pings, and the other players' targets. An engine module like `map_marks`:
solo it lists only the followed mark. Read it from a mod that draws its own
navigation (a compass, a watch) so it points where the PDA does.

| Function | Args | Returns | Notes |
| --- | --- | --- | --- |
| `sticky_pointers.list()` | — | `table` | `{ source, id, rgb, level, pos, gvid }` per arrow, followed mark first. `source` is `"mark"`, `"ping"` or `"party"`; `id` a decimal string (a mark id, a pinged object id, or the player's netid for `"party"`); `rgb` the arrow's tint, `0` for the spot type's own; `level`/`pos` the target's level name and position on it; `gvid` a game vertex on that level to route through, absent when it has none. A target named twice appears once. Allocates a table per call: poll it, don't call it per frame. |

---

## Global free functions

Globals, not methods on an accessor object: the C++ registrations, plus the
three Lua ones from `xrr_core.script` and the `XrrTickWnd` class.

| Function | Args | Returns | Notes |
| --- | --- | --- | --- |
| `xrr_release_entity(id)` | `number` (u16) | — | The correct way to remove an entity. Picks the safe teardown per case: an online alife object gets `GE_DESTROY`, an offline one (or a squad) the alife release, a non-alife server entity `GE_DESTROY`, and an id with no server entity the orphan destroy. **Never call `alife():release()` on an online object** — use this. In a peer session the call is ownership-gated: releasing a host-owned id on a peer is refused with a log line. |
| `xrr_force_destroy_object(id)` | `number` (u16) | — | Low-level `GE_DESTROY` on a local object. Prefer `xrr_release_entity`; this is the orphan fallback it delegates to. Ownership-gated like `xrr_release_entity`. |
| `xrr_is_host_owned(id)` | `number` (u16) | `bool` | The gate's rule as a silent predicate: `true` when releasing this id on this machine would be refused. For code that must decide *before* touching its local bookkeeping. |
| `xrr_release_direct(id)` | `number` (u16) | — | The ungated release — bypasses the ownership gate. Only for peer-local entities the gate cannot classify (shadow anchors); on a host-owned id it desyncs. |
| `xrr_set_news_sound(sound)` | `string` | — | The actor sound sent with the next shared news line this tick; ignored when the caller's line stays local. |
| `xrr_pending_npc_lock_host_id()` | — | `number` | Host id of the NPC currently held by a pending interaction lock (`0` if none). Used to route a dialog/trade action to the right NPC when several peers reach for one at once. |
| `xrr_spawn_actor_item(section)` | `string` | `number` | Spawn a section directly into the local actor's inventory. Returns the new item's id, or `-1` on failure — test `~= -1`, since `-1` is true in Lua. |
| `xrr_with_news_broadcast(fn, ...)` | `function, ...` | fn's own return values | Calls `fn(...)` with every news line it raises on the host sent to the peers, forwarding every argument and returning every result; an error inside `fn` is re-raised after the scope closes. Host news is local by default — use this where host-only logic raises a line meant for the party. |
| `xrr_without_news_broadcast(fn, ...)` | `function, ...` | fn's own return values | The same call with the news kept local, overriding a share scope or a shared origin. For funnels every machine runs from synced state (`send_task`, `relocate_*`) that a shared origin can reach. |
| `xrr_share_news_from(x)` | `string` or `function` | — | Declares a shared origin: a news line the host raises with any frame of script `x` (namespace name), or of function `x`, on the Lua stack goes to the peers. Declare the host-only system, never a funnel it calls. A function declaration misses lines from a `CreateTimeEvent` closure created inside it and from a `return funnel(...)` tail call; a coroutine's lines stay local. Cleared per game start. |
| `xrr_register_cleanup(fn)` | `function` | — | Runs `fn` (in `pcall`) whenever a session ends, on either side — the place to reset module state that holds session data. Register it from `on_game_start` (or file scope), once per game. Defined in `xrr_core.script`. |
| `alife_release_client(se_obj, msg)` / `alife_release_client_id(id, msg)` | `se_obj` or `number`, `string` | — | Either-side release: `alife_release` on the host or solo, `XrrAlife():RequestEntityDespawn` on a peer. Defined in `xrr_core.script`. |
| `XrrTickWnd(period_ms, fn)` | `number, string` | window | A luabind class, not a function: a `CUIWindow` whose children update in C++ every frame and which calls the Lua function named `fn` (`"module.function"`) at most once per `period_ms`. A HUD parent that costs no Lua call per frame. |
| `xrr_news_share_scope_open()` | — | `bool` | Internal: `true` inside an `xrr_with_news_broadcast` scope (not overridden by `xrr_without_news_broadcast`) while hosting with peers. A `CreateTimeEvent` armed then fires inside a share scope too — which is how a time event created inside `xrr_with_news_broadcast` keeps its news shared. |

---

## Additions to engine classes

Methods xrRazom adds to, or changes on, the engine's own Lua classes.

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `cond:ApplyItemEffects(section)` | `string` | `bool` | On `db.actor:cast_Actor():conditions()`. Applies an eatable section's whole effect — instant `eat_*` values, the timed heal, every `boost_*` line — without an item. Works solo too, local player only. `false` when the section lacks a complete set of eatable keys, or while an earlier timed heal is running (then only the boosters land). Absent on other executables: guard with `if cond.ApplyItemEffects then`. |
| `level.show_hold_progress(text, progress)` | `string, number` | — | Draws the hold prompt the co-op rescue uses: `text` on the prompt line (a string-table id or plain text; `$$ACTION_jump$$` and the like name the bound key) over a ring around the crosshair filled to `progress`, `0`–`1`; its colours and size are `system.ltx` `[hud_hold_progress]`. It shows only on frames it is called, so call it every frame the hold is on screen, from `actor_on_update`. Works solo too. In a session the rescue prompt replaces it, and the wounded hint hides it. Absent on other executables: guard with `if level.show_hold_progress then`. |
| `alife():xrr_create_direct(...)` | as `create` | as `create` | The ungated alias of `alife():create`, same overloads. For a peer-side spawn the host has sanctioned — see `SetPeerChainWindow`. |
| `alife():create` / `create_ammo` / `create_on_level` / `register` | unchanged | unchanged | On a connected peer, return `nil` unless the call names the local actor as parent (`create(section, pos, lv, gv, 0)`, `create_ammo(…, 0, …)`, `register` of an actor-parented object) or a peer-chain window is open (see `SetPeerChainWindow`). The peer session arms this on its own, from the moment the peer connects. `create(spawn_id)`, the parentless `create(section, pos, lv, gv)` and `create_on_level` can name no parent, so only the window lets them through. In a session, `register` of an object that is already registered returns it unchanged, on either side. |
| `alife():release` | unchanged | unchanged | On a connected peer, a host-owned object is refused with a log line — see `xrr_release_entity`. |
| `alife():teleport_object` | unchanged | unchanged | In a session a world fixture's move goes through the host, which moves it and tells the peers; on a peer a host-owned NPC or squad is refused. Anything else is the vanilla call. |

---

## Script callbacks

Subscribe with `RegisterScriptCallback(name, fn)` like any vanilla callback.
None of them fires solo, so register unconditionally.

| Callback | Args | Fires |
| --- | --- | --- |
| `xrr_on_peer_item_before_pickup` | `avatar_id, item_id, flags` | Host, on a peer's ground pickup, before the take; `flags.ret_value = false` refuses it. For vetoes from host-only state. [Guide §4.6](modding_guide.md#46-when-a-peer-picks-something-up-or-drops-it-xrr_on_peer_item_take--_drop) |
| `xrr_on_peer_item_take` | `avatar_id, item_id` | Host, just before a peer takes an item off the ground or out of a box or corpse (only for an item online on the host). [Guide §4.6](modding_guide.md#46-when-a-peer-picks-something-up-or-drops-it-xrr_on_peer_item_take--_drop) |
| `xrr_on_peer_item_drop` | `avatar_id, item_id` | Host, just after a peer's dropped item lands on the ground. `avatar_id` is `65535` when the dropper has no avatar there; the item may still be offline, so read it with `alife_object`. |
| `xrr_on_peer_new_character` | `avatar_id` | Host, once per character, when a peer that just created one first goes live, gear already on the avatar. The peer's stand-in for `new_game_equippment`. |
| `xrr_on_player_wounded_changed` | `netid, wounded, reason` | All machines, including the casualty. See [Wounded / rescue](#wounded--rescue). |
| `xrr_on_actor_revived` | `reason, medkit_section[, rescuer_name]` | The revived machine — see [Wounded / rescue](#wounded--rescue). |
| `xrr_on_time_advanced` | `minutes, reason` | Host, once per applied peer time skip — see [Sleep](#sleep). |
| `xrr_on_item_data_applied` | `id` | Any machine, once per item, after another machine's Lua data for it (`se_object` and every declared `m_data` key) is stored. The item may not be online yet: look it up with `level.object_by_id` and return when there is none. An `se_save_var` inside the handler stays on this machine. During a join, a world item is announced after the first `actor_on_update`, not at its spawn; if a mod's `save_state` handler keeps throwing, 30 s later. [Guide §5.7](modding_guide.md#57-per-item-state-it-rides-with-the-item) † |
| `avatar_on_footstep` | `avatar, material, power, mstate` | Every machine, for every *other* player's avatar it sees. [Guide §4.7](modding_guide.md#47-another-players-body-avatar_on_) |
| `avatar_on_jump` | `avatar` | Same. |
| `avatar_on_land` | `avatar, speed` | Same. |
| `avatar_on_attach_vehicle` | `avatar, car, seat` | Same; `seat` 0 is the driver's, k passenger seat k. |
| `avatar_on_detach_vehicle` | `avatar, car, seat` | Same. |
| `avatar_on_weapon_fired` | `avatar, weapon, ammo_elapsed` | Same; the avatar's counterpart of `actor_on_weapon_fired`. |

Two more fire solo too, for the map-mark menu on the PDA map:

| Callback | Args | Fires |
| --- | --- | --- |
| `on_map_mark_right_click` | `property_ui, mark_id` | A mark is right-clicked: add its menu items with `property_ui:AddItem(text, tag)`. Overlapping marks raise it once each. |
| `on_map_mark_menu_clicked` | `property_ui, mark_id, text, tag` | One of those items is clicked. Mark items never reach `map_spot_menu_property_clicked`, and a mark never reaches `map_spot_menu_add_property` or `on_map_right_click`. |

An `xrr_on_*` global that is not in these tables (`xrr_on_stash_cleaned`,
`xrr_on_peer_npc_talk`, …) is an internal handler C++ calls by name, not a
callback: don't register against it or replace it.

Cross-machine events between mods are not callbacks: they go through
`xrr_script_event.register` / `.send` (see [Extension hooks](#extension-hooks)).

Some **vanilla** callbacks also fire for an event the local player did not
cause. On a peer, for an event the host drove: `actor_on_sleep`
(`xrr_patch_weather.script`) and `actor_on_interaction("anomalies", nil,
"pulse")` (`xrr_patch_anomalies.script`). On the host, for an NPC fighting or
killed by a peer's avatar: `npc_on_fighting_actor` and `npc_on_death_callback`
(`xrr_patch_common.script`). A handler that assumes "only for something the
local player did" should check.

---

## Writing a mod against this API

The rules — guards, netid-as-string, i18n packing, and the rest — live in
[`modding_guide.md`](modding_guide.md); start there.
