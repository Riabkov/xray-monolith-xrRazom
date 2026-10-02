# xrRazom Lua API

Everything Lua-callable that xrRazom exports, as registered in
`src/xrGame/xrRazom/net/xrr_net_script.cpp` (`xrr_script_register`).

Seven global accessor functions return seven singleton objects:

| Accessor | Lua class | Domain |
| --- | --- | --- |
| `XrrNet()` | `XrrNetType` | session, connection, config, global toggles |
| `XrrMcm()` | `XrrMcmType` | host-authored MCM settings, the peer's overlay reads |
| `XrrPlayers()` | `XrrPlayersType` | peer avatars, party list, peer→peer actions |
| `XrrMirrors()` | `XrrMirrorsType` | mirror-NPC membership tests |
| `XrrAlife()` | `XrrAlifeType` | entity lifecycle, tasks, quests |
| `XrrPda()` | `XrrPdaType` | the actor's own knowledge and record: knowledge grants, stats, ranking |
| `XrrWorld()` | `XrrWorldType` | world-state sync RPCs |

Plus eight free functions registered in the global namespace (bottom of this doc).

**The accessors never return nil**, even in single-player — they are registered
at script-engine export time and the manager is lazily constructed on first
call. What *is* session-dependent is behaviour: nearly every `Send*` /
`Broadcast*` / `Report*` method self-gates and silently no-ops when there is
no session, or when called from the wrong side (host-only sends no-op on a
peer and vice versa).

You will still see `if XrrNet and XrrNet() then` in xrRazom's own scripts.
That guards the *global* being absent — i.e. the scripts running under a stock
exe without xrRazom compiled in. Copy the idiom if your mod must also work
without xrRazom; the inner `XrrNet()` check is belt-and-braces.

## Contents

- [Conventions used throughout](#conventions-used-throughout)
- [`XrrNet()` — session / connection](#xrrnet--session--connection)
  - [Session state](#session-state)
  - [Starting / ending a session](#starting--ending-a-session)
  - [Settings](#settings)
  - [Cross-machine text (i18n)](#cross-machine-text-i18n)
  - [Extension hooks](#extension-hooks)
- [`XrrMcm()` — host-authored MCM settings](#xrrmcm--host-authored-mcm-settings)
- [`XrrPlayers()` — peer avatars & party](#xrrplayers--peer-avatars--party)
  - [Identity / party list](#identity--party-list)
  - [Peer vars — persistent per-peer key→value store](#peer-vars--persistent-per-peer-keyvalue-store)
  - [Avatar lifecycle (internal)](#avatar-lifecycle-internal)
  - [Peer → peer actions](#peer--peer-actions)
  - [Teleport](#teleport)
  - [Publishing this machine's own state](#publishing-this-machines-own-state)
  - [Save / transition coordination](#save--transition-coordination)
  - [Peer posture queries (for NPC-reaction logic)](#peer-posture-queries-for-npc-reaction-logic)
  - [Wounded / rescue](#wounded--rescue)
  - [Disguise](#disguise)
  - [Warfare](#warfare)
  - [Animations](#animations)
- [`XrrMirrors()` — mirror NPCs](#xrrmirrors--mirror-npcs)
- [`XrrAlife()` — entities, tasks, quests](#xrralife--entities-tasks-quests)
  - [Entity lifecycle & id resolution](#entity-lifecycle--id-resolution)
  - [Tasks](#tasks)
  - [Quest delegation (peer talks to an NPC that lives on the host)](#quest-delegation-peer-talks-to-an-npc-that-lives-on-the-host)
  - [Party-wide fetch items](#party-wide-fetch-items)
  - [Radio bindings](#radio-bindings)
- [`XrrPda()` — the actor's knowledge & record](#xrrpda--the-actors-knowledge--record)
  - [Knowledge grants](#knowledge-grants)
  - [Stats & ranking](#stats--ranking)
  - [PDA contents](#pda-contents)
- [`XrrWorld()` — world state](#xrrworld--world-state)
  - [Interactables & doors](#interactables--doors)
  - [Weather, time, anomalies](#weather-time-anomalies)
  - [HUD & effectors](#hud--effectors)
  - [Containers (boxes / corpses)](#containers-boxes--corpses)
  - [Per-object script store](#per-object-script-store)
  - [World m_data mirror](#world-m_data-mirror)
  - [Stashes](#stashes)
  - [Mines](#mines)
  - [Sleep](#sleep)
  - [Mutant corpse loot](#mutant-corpse-loot)
- [Global free functions](#global-free-functions)
- [Writing a mod against this API](#writing-a-mod-against-this-api)

---

## Conventions used throughout

- **netid** — a peer's Steam64 identity. Always passed and returned as a
  **decimal string**, never a number: `lua_Number` is a double and truncates
  a real Steam64 (~57 bits) at the 53-bit mantissa boundary, silently
  corrupting the low bits. Any parameter named `netid` below is a string.
- **local id** — an engine object id (`obj:id()`), `u16`.
- **host id / server id** — an alife server-object id (`se_obj.id`).
  Since the shared-id-space work, a mirrored NPC/item wears the *same* id on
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

Convenience predicates defined in `xrr_core.script` (not in this file, but
what most patch scripts actually call):

```lua
XrrIsConnected()  -- peer-only: this machine is a connected client
XrrIsHosted()     -- this machine is hosting (host-with-peers gate)
XrrIsHost()       -- host, or solo
XrrIsClient()     -- not XrrIsHost()
```

---

## `XrrNet()` — session / connection

### Session state

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `IsHost()` | — | `bool` | True on the hosting process. Also true solo. |
| `IsListening()` | — | `bool` | Host socket is open — i.e. a session is actually up. |
| `IsConnected()` | — | `bool` | Peer-side: client connection is established. |
| `WillHost()` | — | `bool` | Install-time hosting predicate: `IsListening()`, or the `xrr_host_session` option is on and this machine is neither hosting nor joined yet. The socket opens off the actor's first update, so `IsListening()` is still `false` through `on_game_start` — this is the check for host-only setup that runs there. Undefined at the main menu. |
| `JoinSettling()` | — | `bool` | True while a just-joined peer is still settling: the world sync or the inventory restore hasn't finished. The actor is already alive in the level through both, so anything reading its inventory to decide something reads it empty — gate such checks on this. |
| `GetMySNETID()` | — | `string` | This machine's own netid (decimal string). |
| `GetNickName()` | — | `string` | Local player name. Authored in the `xrr_player_name` console variable; C++ owns assignment, so there is no setter here. Mid-session rename goes through that same console variable — `core/xrr_settings.cpp` applies it (see `xrr_request_name_change` there). |
| `PendingJoinFaction()` | — | `string` | Faction the host assigned this peer at join; `""` if none pending. |
| `HostEcoTier()` | — | `number` (u8) | Economy tier the host announced in `SHOW_START`. |

### Starting / ending a session

Hosting has no Lua entry point at all: the engine tick picks Steam vs LAN and opens
the socket once the level is ready, off the `xrr_host_session` / `xrr_host_steam` /
`xrr_host_lan_port` console variables. Joining is the only side Lua starts.

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `Connect(input)` | `string` | — | Join. `input` is either a Steam64 id or `"IP:PORT"` / `"IP/port=PORT"`. May throw — the menu wraps it in `pcall`. Check `IsConnected()` afterwards; a connect in flight raises the `ConsumeShowConnecting` edge. |
| `EndSession()` | — | — | Tear the session down. |
| `Update()` | — | — | Drives one manager tick. **Only for menu contexts** where the normal in-game update loop isn't running (`ui_main_menu`, the peer-faction dialog). Do not call from gameplay code. |
| `SetGameLoaded(loaded)` | `bool` | — | Tell the manager the level is live. Drives the deferred auto-host and the join gate. |
| `ConsumePendingAutoRejoin()` | — | `bool` | Read-and-clear edge: a rejoin was requested. |
| `ConsumeShowConnecting()` | — | `bool` | Read-and-clear edge: raise the "Connecting…" dialog. |
| `SetPendingError(msg)` | `string` | — | Post an error for the menu watchdog to display. |
| `PendingError()` | — | `string` | Current pending error (`""` if none). May be a string-table token — translate it. |
| `ClearPendingError()` | — | — | |

### Settings

xrRazom's 19 player-facing options are **engine console variables**, not Lua
values: `xrRazom/core/xrr_settings.h` owns the storage and the defaults,
`console_commands.cpp` registers them, Options → xrRazom edits them, and
`user.ltx` persists them. There is nothing to push from Lua, and no `Set*`
binding for any of them.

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
| `PackI18nText(text)` | `string` | `string` | Host-side: decompile a *just-composed* string into locale-portable parts and hex-encode it with an `XRRI18N1:` marker. Call immediately after vanilla composed the string, while the translation journal is still fresh. |
| `UnpackI18nText(blob)` | `string` | `string` | Peer-side: rebuild in the local locale. **Anything without the marker passes through unchanged**, so it is safe to run over plain strings. |

Use this for any Lua-owned channel that ships composed player-facing text
(e.g. the task-offer preview table inside the quest-list blob).

### Extension hooks

| Method | Args | Notes |
| --- | --- | --- |
| `SetClientCreateGate(armed)` | `bool` | The peer-side alife-spawn gate. While armed, Lua-facing `alife():create` / `alife():register` on a peer return `nil` — the host owns world spawning, and a peer-minted id can collide with the host's id space. Actor-parented spawns and `create_ammo` are exempt (the peer owns its own inventory; delta-inventory syncs them like pickups). **xrRazom arms this itself on every connected peer** (`xrr_patch_client.apply`) — mods should not touch it. |
| `SetPeerChainWindow(on)` / `PeerChainWindow()` | `bool` / — | The peer-chain window: one scoped window around a dialog click that bypasses the create gate, forwards a host-owned `alife_release` instead of refusing it, and forwards the peer's field writes to container-held items. Open, `pcall` the chain, close — an error with the window open defeats all three for the session (see `run_peer_chain` in `xrr_patch_workshop.script`). Per-call alternative for a spawn alone: `alife():xrr_create_direct(...)`, the ungated alias of `create`. |
| `XrrMcmDeclare(prefix, authority)` | `string, "host"\|"local"` | **Mod extension point** (a Lua global, not a method — listed here because this is where you look for one). Declares an MCM subtree host-authored or peer-local. Full semantics and the three rules: [`XrrMcm()`](#xrrmcm--host-authored-mcm-settings). |
| `xrr_script_event.register(name, handler)` | `string, function` | **Mod extension point** (a Lua module, not a method — listed here because this is where you look for one). Registers a handler for a named cross-machine event sent with `SendScriptEvent` / `xrr_script_event.send`. See the [modding guide](modding_guide.md#7-telling-another-players-machine-to-do-something-xrr_script_event). |

---

## `XrrMcm()` — host-authored MCM settings

Third-party **MCM** settings are a separate story from the 19 above. While a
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
a declaration made later re-collects on a debounce, and a late `"local"` sends a
`REMOVE` so the peer's own value comes back. The global alias only exists once
xrRazom's module has loaded (`on_game_start` onward); `xrr_mcm_authority.declare`
always works.

Two rules override any declaration, and a third is on you:

- **`key_bind` options are never authored** — per-machine by nature.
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
| `OverlayTag(path)` | `string` | `int` | `-1` when `path` is not host-authored right now; otherwise the stored kind (`0` bool, `1` number, `2` string). **This is the "is the host managing this?" predicate** — use it to grey your own UI. |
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

⚠ **Known gap:** the peer-side MCM panel lock greys **trackbars only**. MCM
populates `_Track` but never `_Check`/`_List`/`_Input`/`_Radio`, so a checkbox on
a locked panel stays clickable and its change silently reverts. Values are never
wrong — the store gate, not the lock, is the correctness mechanism — but the
affordance lies.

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
| `GetPeerLocalIdAt(idx)` | `number` | `number` | The peer's client id; `0` if unresolved. |
| `GetPeerNicknameAt(idx)` | `number` | `string` | Read from the live avatar entity, so it works symmetrically on host and peer (a `peer_db` lookup would return empty on peers). |
| `GetPeerHealthAt(idx)` | `number` | `number` | 0.0–1.0; `0` if dead or unresolved. |
| `GetPeerOutfitAt(idx)` | `number` | `string` | Equipped outfit section; `""` when unknown (fall back to the faction portrait). |
| `GetPeerFactionAt(idx)` | `number` | `string` | Bare community for the faction marker. Host reads its authoritative `peer_db`; peers read the disguise-mirror community, keyed by netid so it survives the avatar going offline during a level transition. |
| `IsPeerHostAt(idx)` | `number` | `bool` | This entry is the session host (leader-star marker). Always `false` on the host itself. |
| `IsPeerWoundedAt(idx)` | `number` | `bool` | "Needs rescue" marker. |
| `GetPeerFaction(nickname)` | `string` | `string` | Host-only: true faction from `peer_db`, keyed by nickname. `""` off the host. |
| `HasPeerData(nickname)` | `string` | `bool` | Host-only: a `peer_db` record exists for this nickname. |
| `GetPeerLocalIdByConn(conn)` | `number` | `number` | Host-side: resolve an inbound handler's `conn` to the acting peer's avatar id. `0` if unresolved. Use this in host-side dialog-delegation handlers so relation changes aim at the *acting* peer rather than the host actor. |
| `PlayerDummyPeerNetid(host_id)` | `number` | `string` | Avatar entity id → owning peer's netid. |
| `IsPlayerDummy(local_id)` | `number` | `bool` | Is this object a peer avatar? **Pass `obj:id()`** — this is a local id, not a host id. |
| `AnyPeerBeyond(radius)` | `number` (float) | `bool` | Any peer avatar farther than `radius` from the local actor. Used to gate actions that require the party to be together. |

### Peer vars — persistent per-peer key→value store

Small mod-specific state that must survive a peer's rejoin and the host's
save/load. On a connected **peer**, `SetPeerVar` writes a local mirror and
reports to the host, which persists the pair in `peer_db` and hands every stored var back at the next proxy spawn — so the
value is already readable when the rejoined peer's Lua polls it. Values are
opaque strings; each consumer owns its key and payload format (first user:
`"arena_deposit"`, the arena gear-box deposit record as a CSV of item ids).
There is no change callback — poll `GetPeerVar` where the value is consumed.
On the **host**, `Set/GetPeerVar` (own vars) is a session-local scratch only
(the host's own persistent state belongs in the actor pstor, which rides the
savegame) — but the `…Of(nickname, …)` pair below is the host-side seam over
every peer's persisted store, for mod logic that must read or stamp per-peer
state from the host. Limits: key ≤ 64 chars, value ≤ 4096, 32 vars per peer.

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `SetPeerVar(key, value)` | `string, string` | — | Own vars. Empty `value` deletes the var. Oversized writes are refused with a log line. |
| `GetPeerVar(key)` | `string` | `string` | Own vars, local mirror; `""` when unset. |
| `SetPeerVarOf(nickname, key, value)` | `3×string` | `bool` | **Host-only** modder seam over ANY peer's stored vars, keyed by nickname like `GetPeerFaction`. Persists in the sidecar; a write to a *connected* peer is pushed to its mirror immediately, a disconnected one receives it at its next spawn. Last writer wins (the owning peer's own `SetPeerVar` and this seam share one store — pick distinct keys per consumer). `false` on bad args / unknown nickname / var cap. |
| `GetPeerVarOf(nickname, key)` | `2×string` | `string` | **Host-only** read of any peer's stored var; `""` when unset, off-host, or unknown nickname. |

Related: the **actor pstor is split by ownership**. Host-owned quest/world
keys (the ESSENTIALS allowlist, `sync/xrr_pstor_essentials.h`: task-id keys
and their `_fetch`/`_fetch_count` derivatives, `*_target_id`, audited story
literals, the DRX families) are delivered host→peer at join and on task
refresh. **Every other key is per-player**: a peer's own
`save_var(db.actor, …)` values stand, are captured every few seconds,
persisted per player in the host's save sidecar, and restored at rejoin — so
plain per-player pstor state needs no peer-var bridge. The **`xrr_local_`**
prefix marks a key machine-local: it never crosses the wire, and on the host
it rides the savegame (e.g. `xrr_local_arena_deposit`).

### Avatar lifecycle (internal)

| Method | Args | Notes |
| --- | --- | --- |
| `SpawnPeerProxy(netid, nickname, visual, faction, weapon_section, active_slot, x, y, z, lvid, gvid)` | `string, string, string, string, string, number(u8), 3×float, number, number` | Host-side spawn of a peer's avatar. Driven by the join flow — you should not need this. |
| `EmitJoinSyncTo(netid)` | `string` | Host: re-send the Phase-A join snapshot bundle to one peer. |
| `SendLoadLevel(netid, level, lvid, gvid, x, y, z, faction)` | `string, string, 2×number, 3×float, string` | Host: send a returning peer into a level. The peer's saved `peer_db` position takes precedence over the passed one when it is on the same level and resolves to a valid vertex. |
| `SendShowStart(netid, level, lvid, gvid, x, y, z, game_mode_flags, eco_tier)` | `string, string, 2×number, 3×float, 2×number(u8)` | Host: send a *new* peer its start location + session rules. |
| `SendCharacterSelect(faction, money, items_str)` | `string, number, string` | Peer → host: submit the new-game menu's faction + loadout. `items_str` is `"section:count,section:count,…"`, already ammo-expanded by the menu. Host builds the authoritative record and replies with `LOAD_LEVEL`. |

### Peer → peer actions

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `SendGiveItem(target_netid, item_id)` | `string, number` | — | Hand one item to another player. |
| `SendGiftSection(target_netid, section, condition)` | `string, string, float` | — | **Host → one peer:** spawn `section` at `condition` into that player's inventory — the "gift leg" use-intent handlers answer a peer's pickup with (see `host_pickup` in `xrr_patch_hideout_furniture.script`). |
| `SendMoneyTransfer(target_netid, amount)` | `string, number` | `number` | Clamps to the local actor's balance, deducts and sends in one step. Returns the amount **actually** sent — `0` means refused (broke, bad target, no session). Pre-clamp to `db.actor:money()` in Lua so the value fits `u32`. |
| `SendChat(text)` | `string` | — | Co-op text chat. C++ owns the echo, transmission and overlay — there is no inbound Lua callback to write. |
| `SetChatInputOpen(open)` | `bool` | — | Tell C++ the chat input box is focused (suppresses game input binds). |
| `SendScriptEvent(target, name, args)` | `string, string, string` | `bool` | A named mod event to `""` (every other player), `"host"`, or a decimal netid. `true` when handed to the network. Not state — see the [modding guide](modding_guide.md#7-telling-another-players-machine-to-do-something-xrr_script_event); call through `xrr_script_event.send` rather than this directly. |

### Teleport

| Method | Args | Notes |
| --- | --- | --- |
| `SendTeleportAll(dx, dy, dz, heading, ox, oy, oz, gvid)` | 7×`float`, `int` | Host: teleport everyone. `dest` = `(dx,dy,dz)`, `origin` = `(ox,oy,oz)` (used with `xrr_teleport_radius` to pick who comes along), `gvid` = destination game-vertex id. **Pass `heading >= 9.0e9` to mean "no look direction"**. |
| `SendTeleportRequest(...)` | same | Peer: ask the host to run the same teleport. |

The local actor is never moved by these calls directly — it moves when the
`OnTeleportApply` callback fires.

### Publishing this machine's own state

The local player reporting what only it can know, for the party to read back
through the peer queries above.

| Method | Args | Notes |
| --- | --- | --- |
| `SetLocalStatsBlob(blob)` | `string` | Publish this machine's serialized stats for the party. |
| `SetLocalConditionBlob(blob)` | `string` | Publish this machine's serialized actor-condition state. |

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
| `IsProxySafemode(local_id)` | `number` | `bool` | Weapon lowered (the B key). |
| `IsProxyWeaponStrapped(local_id)` | `number` | `bool` | Weapon slung on the back. Needed because the avatar keeps the strapped weapon as its active item, so `active_item()` alone reports "weapon in hand". |

### Wounded / rescue

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `IsLocalWounded()` | — | `bool` | Local player is in the downed state. |
| `RescueKeyDown()` | — | `bool` | Rescue key currently held (poll from a key callback). |
| `RescueKeyUp()` | — | — | Notify release. |

The rescued machine fires the `xrr_on_actor_revived` script callback — args `(reason, medkit_section)`, reason 0 = rescued by a teammate (section = the medkit the rescuer spent; its engine influence is already applied), 1 = self-recovery (section `""`) — once the local player is back up inside the session. A mod that keeps its own lethal health state and resets it only on vanilla death gets its reset there (`xrr_patch_bhs`, `xrr_patch_arszi_psy`); a session-gate exit fires nothing, since vanilla rules apply again.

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
| `NearestPlayerInRangeXZ(x, z, max_dist)` | 3×`float` | `string` | Host-only. Nearest player within `max_dist` (horizontal XZ) of `(x,z)`: `""` = none, `"host"` = the host actor, otherwise a decimal netid. Lets a peer standing on an unowned base trigger and sustain a capture the same way the host actor does. |

### Animations

| Method | Args | Notes |
| --- | --- | --- |
| `SendPeerAnim(motion, duration, sound)` | `string, float, string` | Broadcast a torso animation played by the local player. |
| `SendPeerAnimItem(motion, duration, sound, item)` | `string, float, string, string` | Same, with an item section shown in hands. |
| `SendPeerAnimLoopItem(motion, duration, sound, item)` | `string, float, string, string` | Looping variant. |

---

## `XrrMirrors()` — mirror NPCs

A **mirror** is a peer-side clone of an NPC that lives online on the host.
Since mirrors wear the host's id, the old id-translation methods had nothing
left to translate; what callers actually need is membership.

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `IsMirror(id)` | `number` | `bool` | Is this local id one of the host's clones? |
| `IsMirrorOrCorpse(id)` | `number` | `bool` | Same, but a mirror that has died still counts. |

Mirrors have their AI severed in C++ (`xrr_is_mirror_npc` cuts `UpdateCL` and
`shedule_Update`). Do not attach scheme logic to them.

> **Removed:** `ClientId`, `ClientIdIncludingDead`, `HostId`. If you have a mod
> calling these, replace an `x = XrrMirrors():ClientId(host_id)` translation
> with `host_id` itself, and a `~= 0` / `~= 65535` presence test with
> `IsMirror(id)` or `XrrAlife():GetLocalItemIDByHostID(id)`.

---

## `XrrAlife()` — entities, tasks, quests

### Entity lifecycle & id resolution

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `RequestEntityDespawn(se_id)` | `number` (u16) | — | Ask the host to release a server entity. Peers must never call `alife():release()` on an online object directly. |
| `GetLocalItemIDByHostID(host_id)` | `number` | `number` (u16) | Ids are shared now, so this is really a **presence** test: returns `host_id` when this machine has the object (online or in alife), and `65535` when it does not. Callers branch on that. |
| `StashHostId(local_id)` | `number` | `number` | Peer-side: a deployed stash anchor (sleeping bag / tent bed) → its host server id, so a pack-up despawn can be forwarded. Returns `0` when the id isn't a tracked stash anchor. Stash anchors are the last class a peer still mints locally, so identity does not cover them. |
| `SquadAnchor(host_id)` | `number` | `number` (u16) | Peer-side: squad srv id (or its commander's srv id) → a local anchor to hang a task marker on — the commander's mirror, or an on-demand invisible beacon. `65535` when not a registry squad. Also stamps a task-reference time so the beacon stays alive while a task rides it. |
| `HostIdIsSquad(host_id)` | `number` | `bool` | Host-side: is this srv id a tracked squad (or its commander)? Gates the task-drift re-broadcast. |
| `PinShadow(se_id)` | `number` (u16) | — | Marks a peer-local shadow anchor (map-spot-only entity) as never-online and never-saved. Done in C++ because the Lua `can_switch_online` binding is missing on several server-class hierarchies — calling it directly throws and aborts the whole task handler. |
| `SetItemCondition(item_id, condition)` | `number(u16), float` | `bool` | Host: write a world item's condition onto its server entity (and the live object, when there is one). The engine gives Lua no setter for an *offline* item, which is why `game_setup` parks its roll until pickup. An item already announced to peers states the change as `ITEM_STATE`; one still queued carries it in its spawn. Clamped to 0–1. `false` on a peer, or when the id is not an alife item. The entity is not the whole truth for condition — the vanilla binder tables (`bind_item.item_condition`, `item_device.dev_condition`) restore over it on the binder's first update, so write those too (see `bake` in `xrr_patch_game_setup.script`). |
| `SetAmmoCount(item_id, count)` | `number(u16), number(u16)` | `bool` | Same, for an ammo box's round count. No binder table shadows this one. |

### Tasks

| Method | Args | Notes |
| --- | --- | --- |
| `SendGetTask(task, giver_id, stage, target_id, title, descr)` | `string, number, number(u16), number, 2×string` | Announce a task pickup to the party. `title`/`descr` are the host's rendered task text — peers display them instead of re-running the title/description functors against state they don't have. |
| `SendForcedTaskState(task_id, state)` | `string, number(u8)` | Force a task's state across the party. Observed values: `1` = failed, `2` = completed, `3` = cancelled by actor. |
| `SendTaskEnemySpot(task_id, show, squad_srv_id)` | `string, bool, number` | Host: the assault-task "Unknown enemy" red spot. Send on the edge, then keep alive with a ~5 s repeat while shown. |
| `SetPeerDialogActive(on)` | `bool` | Arm alongside a temporary NPC dialog entry so the vanilla task generators' `db.actor:is_talking()` guard agrees with the peer-dialog shim it guards. |
| `SetNpcFlags(npc_id, talkable, trader)` | `number(u16), bool, bool` | Host: feed the per-NPC capability bits `xrr_patch_meet` re-evaluates on the vanilla usability cadence — "may peers talk to this NPC" (xr_meet's `use` condlist against the nearest peer avatar) and "the NPC's logic declares a `trade` line". C++ dedupes and broadcasts the flips (`NPC_FLAGS`). |
| `IsNpcTrader(npc_id)` | `number(u16)` → `bool` | Peer: the replicated trader bit. A mirror runs no xr_logic, so vanilla's `utils_obj.is_trader` cannot see the trade line itself — the patch in `xrr_patch_client` consults this first. |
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
| `SendQuestReward(task_id, money, items_blob, gw_blob)` | `string, number(s32), string, string` | Host → party: money, items, goodwill changes. |
| `SendFactionSet(conn, community)` | `number, string` | Host commands **one** peer (by the `conn` from its accept) to change its true faction locally. Used by the DRX cf-task redirect so the host's own actor stays unchanged. Host-only. |

### Party-wide fetch items

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `PartyItemCount(section)` | `string` | `number` | **Host-only** (returns `0` elsewhere). Sum of all connected peers' holdings of `section`, read straight from the host's peer inventory mirror — quest items included. **Unit matches vanilla:** *uses* for a multi-use section, *instances* otherwise. Counting instances under-reports every `[medical]` section (medkits, bandages, stimpacks all carry `max_uses = 2`). |
| `ConsumePartyItems(section, count)` | `string, number(u16)` | — | Host: distribute a turn-in's remaining consume across the party after the host removed its own share. Removes by entity id, so each removal reaches its owner unambiguously. |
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

| Method | Args | Notes |
| --- | --- | --- |
| `SendAchievementEarned(name)` | `string` | Call from `actor_on_achievement_earned` after vanilla applied its own rewards. |
| `IsApplyingRemoteAchievement()` | — → `bool` | True inside the remote-apply scope. Guard your own achievement hooks with this to avoid re-broadcasting. |
| `IsApplyingRemoteInfo()` | — → `bool` | True while a *synced* info portion is being applied to the local actor. Lets `actor_on_info_callback` distinguish an info this client originated (local dialog/action) from one received over the wire — used to attribute restrictor-given quest items to the player who actually triggered them. |
| `SendRouteOpened(map1, map2)` | `string, string` | Route discovery — call after the route was applied locally. |
| `SendEncyclopediaUnlocked(section)` | `string` | Call after the vanilla `unlock_note`/`unlock_article` original returned true. |
| `BlockInfoPortion(name)` | `string` | **Mod extension point.** Adds `name` to the info-portion send filter, so giving/disabling it locally is *not* replicated to other players. Use for infos that are per-player state masquerading as world state (personal UI flags, per-actor gates). xrRazom ships its own built-in blocked list — this API exists for mods to extend it. |
| `IsLocalInfoPortion(name)` | `string` → `bool` | True when `name` never leaves this machine: the built-in list, the `ui_` prefix, or a `BlockInfoPortion` entry. |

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
| `SendPdaInfo(blob, blob_len)` | `string, number` | Push a serialized PDA-info payload. |
| `SendPdaStashReveal(box_id, spot_type, hint)` | `number, string, string` | Reveal a stash on the party's maps. |

---

## `XrrWorld()` — world state

### Interactables & doors

| Method | Args | Notes |
| --- | --- | --- |
| `SendInteract(obj_id, type, state)` | `number(u16), number(u8), bool` | Toggle a shared interactable. `type`: `0` = campfire, `2` = button. |
| `SendUseIntent(verb, obj_id, state, args)` | `string, number(u16), number(u8), string` | Peer → host: the use-intent envelope. Don't call it raw — go through `xrr_use_intent.request` / `.register`, which add resolve-or-request, in-flight dedup and timeouts on top. |
| `SendLogicSection(obj_id, section)` | `number(u16), string` | An object's active `xr_logic` section. Doors: any machine. Restrictors: host only — the host refuses one sent by a peer. |
| `SendRadioChannelState(channel, kind, name)` | `2×number(u8), string` | Host → party: what a radio channel is playing. `xrr_patch_radio_fm.script` owns the channel/kind vocabulary. |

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
| `SendWorldEffector(kind, name, id, loop, param)` | `number(u8), string, number(u16), number(u8), float` | Post-process / camera / sound / particle effects. `kind`: `0` stop-cam, `1` cam, `2` add pp, `3` remove pp, `4` add complex, `5` remove complex, `6` sound, `7` particle, `8` set pp factor. `loop` is `0`/`1`. The C++ relay is kind-agnostic — it forwards the tuple to the `OnWorldEffector` Lua handler, which owns the meaning. Peers apply relayed effectors in a separate id space so they cannot collide with peer-local handles. |

### Containers (boxes / corpses)

Peer-side container edits are **request/echo with no local prediction** — the
host's authoritative result states the outcome as fact.

| Method | Args | Notes |
| --- | --- | --- |
| `RequestContainerContents(id, kind)` | `number(u16), number(u8)` | Peer → host on open. `kind`: `0` = box, `1` = corpse. Self-gates (session active, not host) and debounces on the synced-container TTL. Needed because Anomaly's inventory UI opens boxes straight from the use callback, never through the engine path where the C++ request hook lives. |
| `BroadcastContainerContents(id, kind)` | `number(u16), number(u8)` | Host → party: push authoritative contents. Same `kind` mapping. |
| `SendContainerDetach(cont_id, wpn_id, typ)` | `number, number, number(u8)` | Peer → host: detach an addon from a weapon inside a container. `typ`: `0` scope, `1` silencer, `2` grenade launcher. |
| `SendContainerUnload(cont_id, wpn_id)` | `number, number` | Peer → host: unload a weapon inside a container. |
| `SendContainerDisassemble(cont_id, item_id, tool_section)` | `number, number, string` | Peer → host: disassemble inside a container. The peer's local half is tool wear + statistic + animation only; the parts arrive via the host's facts. |
| `IsItemIntentPending(local_id)` | `number` | Returns `bool`: `true` while an item action routed to the host has no answer yet. Veto the click on `true`; there is no container analogue of the ground-item feel-deny, so this is it. |

### Per-object script store

| Method | Args | Notes |
| --- | --- | --- |
| `MarkSeObjectDirty(id)` | `number` | A server object's Lua store (`se_save_var`) changed — queue it for sync. Self-gates off-session; C++ routes the write to the channel owning the entity's class and holds the coalescing/change gates. Normally never called by hand: the `_G.se_save_var` wrap in `xrr_patch_se_store.script` already marks every write. |

### World m_data mirror

A separate channel from the per-object store above: it mirrors selected keys
out of the host's global `m_data` table to peers, which never save and so
would otherwise read that table empty. The manifest in
`xrr_world_mdata.script` bounds which keys travel; the host rotates one
manifest key out every 5 s on its own.

| Method | Args | Notes |
| --- | --- | --- |
| `TouchWorldMData(key)` | `string` | Host: broadcast one manifest key's current value now instead of waiting for its rotation slot. Diffs against the same cache the rotation uses, so a touch that changed nothing costs nothing. `key` must be on the `xrr_world_mdata_manifest` list — an unlisted key is refused with a log line. Self-gates off-host and with no peers connected. |

### Stashes

| Method | Args | Notes |
| --- | --- | --- |
| `SendPeerStashDeploy(section, x, y, z, lvid, gvid, hint, spot_type, item_section)` | `string, 3×float, number, number(u16), 3×string` | Peer deployed a stash / sleeping bag / tent. |
| `SendPeerStashCleaned(host_id)` | `number` | Peer emptied a treasure stash — removes the map spot party-wide. |

### Mines

| Method | Args | Notes |
| --- | --- | --- |
| `SendPeerMinePlant(section, mode, delay, x, y, z, lvid, gvid)` | `string, 2×number(u8), 3×float, number, number(u16)` | Peer → host: plant request. Trigger + explosion are host-authoritative (peers replay via `EXPLOSIVE_EXPLODE`). |

### Sleep

| Method | Args | Notes |
| --- | --- | --- |
| `SendSleepRequest(hours)` | `number(u8)` | Peer → host. Gated on the party being within ~5 m. |
| `BroadcastSleepBegin(hours)` | `number(u8)` | Host → party: the time skip is happening now. |
| `ArmTimeForward(reason)` / `DisarmTimeForward()` | `number(u8)` / — | Wrap a call whose time cost should advance the shared clock: a peer's blocked jump is forwarded as TIME_ADVANCE_REQUEST with `reason` instead of dropped. Inert on host/solo. Disarm from a path the wrapped call cannot skip — the latch survives a throw. |

The host fires the `xrr_on_time_advanced` script callback — args `(minutes, reason)` — once per applied TIME_ADVANCE_REQUEST, after its own emission latches. A patch that owes the party something for its reason registers there rather than being called by name.

### Mutant corpse loot

Host-authoritative virtual loot — a mutant corpse has no real inventory.

| Method | Args | Returns | Notes |
| --- | --- | --- | --- |
| `SendMutantLootRequest(local_corpse_id)` | `number` | `bool` | Peer: ask to loot. `false` = refused / not applicable. |
| `SendMutantLootClose(local_corpse_id, more_loot)` | `number, bool` | — | Peer: finished; report whether anything is left. |
| `SendMutantLootedEdge(host_corpse_id, looted)` | `number, bool` | — | Host → party: the corpse's looted flag flipped. |

---

## Global free functions

Registered in the Lua global namespace, not on an accessor object.

| Function | Args | Returns | Notes |
| --- | --- | --- | --- |
| `xrr_release_entity(id)` | `number` (u16) | — | The correct way to remove an entity. Picks the safe teardown per case: server-side release when there is a CSE, `GE_DESTROY` when the object is online, orphan destroy when there is no CSE. **Never call `alife():release()` on an online object** — use this. In a peer session the call is ownership-gated: releasing a host-owned id on a peer is refused with a log line. |
| `xrr_force_destroy_object(id)` | `number` (u16) | — | Low-level `GE_DESTROY` on a local object. Prefer `xrr_release_entity`; this is the orphan fallback it delegates to. Ownership-gated like `xrr_release_entity`. |
| `xrr_is_host_owned(id)` | `number` (u16) | `bool` | The gate's rule as a silent predicate: `true` when releasing this id on this machine would be refused. For code that must decide *before* touching its local bookkeeping. |
| `xrr_release_direct(id)` | `number` (u16) | — | The ungated release — bypasses the ownership gate. Only for peer-local entities the gate cannot classify (shadow anchors); on a host-owned id it desyncs. |
| `xrr_set_news_sound(sound)` | `string` | — | The actor sound sent with the next shared news line this tick; ignored when the caller's line stays local. |
| `xrr_pending_npc_lock_host_id()` | — | `number` | Host id of the NPC currently held by a pending interaction lock (`0` if none). Used to route a dialog/trade action to the right NPC when several peers reach for one at once. |
| `xrr_spawn_actor_item(section)` | `string` | `bool` | Spawn a section directly into the local actor's inventory. Returns success. |
| `xrr_with_news_broadcast(fn, ...)` | `function, ...` | fn's own return values | Calls `fn(...)` with every news line it raises on the host sent to the peers as `GAME_NEWS`, forwarding every argument and returning every result; an error inside `fn` is re-raised after the scope closes. Host news is local by default — use this where host-only logic raises a line meant for the party. |
| `xrr_without_news_broadcast(fn, ...)` | `function, ...` | fn's own return values | The same call with the news kept local, overriding a share scope or a shared origin. For funnels every machine runs from synced state (`send_task`, `relocate_*`) that a shared origin can reach. |
| `xrr_share_news_from(x)` | `string` or `function` | — | Declares a shared origin: a news line the host raises with any frame of script `x` (namespace name), or of function `x`, on the Lua stack goes to the peers. Declare the host-only system, never a funnel it calls. A function declaration misses lines from a `CreateTimeEvent` closure created inside it and from a `return funnel(...)` tail call; a coroutine's lines stay local. Cleared per game start. |

---

## Writing a mod against this API

The rules — guards, netid-as-string, i18n packing, and the rest — live in
[`modding_guide.md`](modding_guide.md); start there.
