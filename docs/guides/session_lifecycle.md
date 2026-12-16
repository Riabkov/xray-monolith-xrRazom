# Session lifecycle: connect, join, transitions and saves

This guide describes a co-op session from the peer's connect to the host's quit. It gives the model
and the traps; the engine underneath is in `docs/engine/`.

Companions, linked instead of repeated:
- [world_sync_overview.md](world_sync_overview.md): what the join sends about the world (the cut, the
  join bulk, creature edges, reach).
- [networking.md](../engine/networking.md): threads, the dispatch pumps, join-flow messages, the
  actor-state hold, the `LOAD_LEVEL` drop, the world clock.
- [alife-objects-ids.md](../engine/alife-objects-ids.md): the id generator, the lease, reservations
  across a rebuild, saving and `flCanSave`.
- [lua-script-env.md](../engine/lua-script-env.md): the Lua VM's lifetime, the `_G` export rule,
  `level.present()` during a boot.

Where files live:
- `core/`, `net/`, `sync/`, `player/` and `mirror/` are under `src/xrGame/xrRazom/`. Other bare engine
  files are in `src/xrGame/`.
- A bare `*.script` is in `xrRazom/gamedata/scripts/`.

## Contents

- [Roles](#roles) — host, peer, and the session predicates.
- [The main menu](#the-main-menu) — connect, the connecting and error boxes, the faction screen, quit.
- [Connect: the HELLO checks](#connect-the-hello-checks) — what the host checks, in order, before a
  peer may join; the config diff; the nickname as identity and the rename.
- [Join](#join) — known player or new character, the one ordered stream, the boot hold, the
  load-screen hold, join notices.
- [Ids in a session](#ids-in-a-session) — the lease and the stable gear ids.
- [Moving the party](#moving-the-party) — `LOAD_LEVEL` and its three branches, the wrong-level
  redirect, the loading-peer barrier, the host's save load.
- [Saves](#saves) — the host owns them; the two save gates; the sidecar; the new-character autosave.
- [Host-authored rules](#host-authored-rules) — xrRazom's settings and their classes, the MCM overlay
  and its `options/` channel, the lock, difficulty, the clock.
- [Actor pstor and m_data](#actor-pstor-and-m_data) — which script-storage keys are the host's and which
  are the player's, and how each direction travels.
- [C++ and Lua](#c-and-lua) — who may call whom, by phase.
- [Cross-module invariants](#cross-module-invariants)
- [Log lines that prove it](#log-lines-that-prove-it)
- [Decisions that stand](#decisions-that-stand)
- [Known gaps](#known-gaps)

## Roles

**The host runs the only authoritative simulation.** It is a listen server: its own a-life, its own
actor, and one `CXrrPeerAvatar` per connected peer. A peer runs a full single-player a-life of its
own, filled with the host's world ([world_sync_overview.md](world_sync_overview.md#the-model)). On a
peer every `CCustomMonster` and `CAI_Crow` is the host's, and its AI is cut in C++.

**Host loss ends the session.** There is no host migration. When the host quits or drops, each peer
gets `SESSION_RESET` or a lost connection, and `OnSessionLost` (`xrr_net_client.script`) returns it to
the menu. A peer cannot continue alone, because it has no save of its own (see [Saves](#saves)).

**A full send buffer ends the link †.** Once a connection's unsent bytes pass
`XRR_NET_SEND_BUFFER_BYTES` (`net/xrr_net_sockets.h`), GNS refuses every reliable send to it with
`k_EResultLimitExceeded` (25) while the connection still stands. The refused message is lost and the
ordered stream has a hole nothing repairs, so `xrr_reliable_send_refused` (`net/xrr_net_rpc.cpp`),
called with the result of every reliable send (`XrrRpcDispatcher::send_reliable_pkt`) and relay
(`xrr_relay`, `net/xrr_send.cpp`), ends the link on 25:
- the host closes that peer, without linger, with `ui_xrr_connection_lost` through
  `XrrNetManager::close_peer_conn` → `XrrLink::close_peer`. That queues the connection for
  `drain_pending_disconnects`, which marks it departing; until that drain, at the next frame's
  start, fan-outs still list it and each send logs `res=8`. `close_peer` queues only when
  `CloseConnection` accepted the handle, so a connection is closed and queued once, whichever of
  this path, the rows path, the world path or the relay gets there first;
- a peer whose own send to the host is refused ends its session through `XrrLink::lose_host`: a
  lingering close with end reason 1000 (`k_ESteamNetConnectionEnd_App_Generic`) and the debug text
  `send buffer full`, so what was queued ahead of the refused message is still delivered, then the
  main thread's session-lost path with that reason, so the menu shows it. A linger is bounded by the
  library's own connection timeout †.

Sends run on the main thread, on `GameThread` (scheduler and a-life hooks, see
[threads-timing.md](../engine/threads-timing.md#xrrazom-code-on-worker-threads)) and, for the peer's
`HELLO`, on the link's poll thread, so neither branch writes the player table. The peer's loss and a
remote close both release the link through `XrrClient::release`, so exactly one of them writes the
close reason. A `HELLO` refused this way never reports the link connected (`XrrLink::poll_loop`).

Only `xrr_reliable_send_refused` keys on the result: it never closes on 3 (`k_EResultNoConnection`,
a connection already ending, normal around a disconnect) or 8 (`k_EResultInvalidParam`: a bad
handle, a send after our own close, or an oversized message). The world-subscribed, not-ready
joiner's paths still close on any failed send: `xrr_send_world_to_conn`, the `World` branch of
`xrr_relay` and the rows cut's `send_failed` (`sync/xrr_world_rows.cpp`), with
`ui_xrr_session_lost_during_load`. A refused unreliable send is ignored: its data is replaced by the
next one, and the next reliable send to that connection closes it. The rows cut keeps its own buffer
check before it sends (`xrr_world_rows_send`). `xrr_test_fail_send … <peer|any> 25` forces the
refusal (`tools/xrr_test/COMMANDS.md`).
Whether the close reason reaches the other side over the Steam relay is unverified †; the library
delivers it on the direct UDP path.

**Session predicates differ by side.** On `XrrNetManager` (`net/xrr_net_manager.h`):
- `is_session_active()` is true on a host, and on a peer while it is connected.
- `has_active_peers()` is true when there is someone to sync with.

In Lua, `XrrHosting` is the host's predicate (true even with no peers yet) and `XrrPeering` is the
peer's; neither is true in solo play. `XrrPeering` is `XrrNetManager::is_peering`, which also holds
from the peer's a-life load until `end_objects`, so it outlives a lost link †; `XrrIsConnected()` is the
link alone and is false the moment it drops. `XrrHosting` is false through `on_game_start` on the
host's first world entry ([lua-script-env.md](../engine/lua-script-env.md#engine-lifecycle-points-seen-from-lua)).

**A host session starts only with an open listen socket.** `start_host` / `start_host_lan`
(`net/xrr_net_manager.cpp`) return before `enter_session` when `XrrLink::open_listen_steam` /
`open_listen_lan` fails (a LAN port already bound, say), and the link keeps no poll group or LAN
identity. The process stays solo: `is_session_active()`, `XrrSessionActive` and `XrrHosting` all read
false. `start_host_auto` returns 0 without firing `OnConnected`, so `OnHostAutoStarted`
(`xrr_net_client.script`) shows its "failed to start server" tip. The auto-start latch re-arms on the
next world entry, which tries again. The Steam P2P failure branch is †.

## The main menu

`xrr_menu.script` patches whichever `ui_main_menu.script` won the layer chain; the seams
(`modxml_xrr_main_menu.script`, `main_menu_on_init`, class-method assignment) are in
[ui.md](../engine/ui.md#the-main-menu). `xrr_menu.INSTANCE` is the menu of the
moment; C++ and `xrr_net_client.script` reach the menu only through it.

**Connect opens a direct-IP box.** `OnButton_multiplayer_clicked` opens `msg_box_xrr_direct_ip`,
pre-filled with the saved address (`axr_options.ltx` `[xrrazom] last_ip`; Remember is ticked when one is
saved). OK (`OnMsgYes`, mode 4) trims the input (default `127.0.0.1`), stores or clears the address and
calls `Connect` under `pcall`: a throw becomes `SetPendingError`, a call that leaves no connection shows
`ui_xrr_invalid_address`.

**`Update` drives the rest from polls** (after the base `Update`):
- the connecting box mirrors `IsConnecting`, which C++ owns: a peer session (`m_awaiting_host`, set
  by `enter_session` for every peer join) whose host has not answered, at no level. The answer is
  `on_host_answered`, called by `handle_show_start` and by `handle_load_level`'s pre-game branch for
  a returning peer † only once their `xrr_menu.INSTANCE` call (`ShowFactionUI`, `StartGame`) ran: a
  call that found no menu or threw leaves the connect waiting, so the box stays up with its Cancel
  (after a `LOAD_LEVEL` the branch has already entered `Booting`, so `shroud_reconcile` keeps input
  locked and that Cancel cannot be clicked †).
  The box rises while it holds; when it drops, an answered connect closes the box (`ShowFactionUI`
  and `StartGame` usually closed it already) and a lost one shows the failure below. Its OK
  (`OnXrrMsgOk`) is `CancelConnect`, which ends the session only while `IsConnecting` still holds.
  Being a state, not an edge, nothing stays armed for a menu that was hidden when the host answered
  (a trial hand-off that drains `SHOW_START` in its own tick, or a Steam overlay join behind a
  sub-dialog †): an in-world ESC can neither raise the box nor end a session under a world that stays;
- connecting and no longer connected → `OnXrrConnectFailed(PendingError())` (a token is translated,
  else the text is shown, else `ui_xrr_connection_failed`);
- otherwise a non-empty `PendingError()` (a mid-game loss, kept across the disconnect) is shown once;
- `ConsumePendingAutoRejoin()` with no level → `StartGame`.

`OnSessionReset`, `OnSessionLost` and `close_faction_screen` (`xrr_net_client.script`) take fast paths
through `INSTANCE`: connecting → `OnXrrConnectFailed`; faction screen open → `CloseToMenu` and a queued
error.

**The faction screen splits by role.** `ShowFactionUI` on a connected peer shows
`xrr_ui_peer_faction.UIPeerFaction` (cached per menu, cleared on a locale change); the host and solo get
vanilla `UINewGame`. `xrr_patch_currency.apply_menu()` runs at every menu construction, because the
faction screen is pre-game.

**`StartGame` replaces vanilla's, it does not wrap it.** It closes the connecting box, disconnects a
running a-life, unpauses the device and starts `server(all/single/alife/new) client(localhost)`, without
vanilla's closing `main_menu off`. On a hosting process it first ends the session (`IsListening`): a new
game is a new world, and a session carried into `fake_start` would route a joiner nowhere. The host's
auto-start opens a fresh one on the new world's first level (`tests/new_game_ends_session.lua`). A
peer's rejoin also comes through `StartGame` and keeps its link.

**A join from inside a world is a trial; the world is left only once the host accepts.** A world
cannot be joined in place: it would become half a peer world, its saves and level changes forwarded
to the host. And every role predicate reads the session link (`is_session_active`, `is_peering`, and
through them `XrrPeering` and the bridge predicates), so the link a join opens from a world cannot be
that one. With `g_pGameLevel` set, `join_host` and `join_host_lan` (the `Connect` bind), and the Steam
join (overlay Join Game or a cold-start `+connect`, in `service_session_lifecycle`, ahead of its
"session already active" test), call `XrrNetManager::start_join_trial` instead and return false
(`net/xrr_net_manager.cpp`):
- The world must be ready (`xrr_world_ready()`), and in a session also live (`is_game_loaded()`, which
  an ended session takes down for the rest of a world that carries on solo); on a load screen or in a
  peer boot not yet live it logs `<route> refused: the world is still loading` and opens nothing. A
  join to the host this peer is already in is only logged, by Steam id (`XrrLink::host_steam64`) or,
  in a LAN session, by address (`XrrLink::is_host_address`): the host ignores a second `HELLO` from an
  id it knows, so nothing would ever end that trial †.
- Otherwise `XrrLink::start_trial_steam` / `start_trial_lan` open a second client, `m_trial`, that no
  predicate reads. Its `HELLO` goes out from the poll thread as usual, carrying the id the session will
  have (Steam or LAN), whatever a hosting session's `m_is_lan` says. The host runs its ordinary
  [HELLO checks](#connect-the-hello-checks); it cannot tell a trial from a menu join.
- `service_join_trial`, at the top of `service_session_lifecycle`, reads only the trial link, one
  message at a time. `HELLO_MODS_DIFF` is handled inline as on the session link. The host sends
  nothing else before it accepts, and rejects by closing with a token; the acceptance is the first
  `MCM_AUTHORITY` (`XrrMcmSync::send_snapshot`, the first message `answer_hello` sends an accepted
  join). Only an unreliable send can overtake it, and such a message is dropped. The `MCM_AUTHORITY` is
  kept; everything after it stays queued on the connection.
- A close (`XrrLink::take_trial_lost`, which salvages a diff still in the dead connection), a failed
  connect, or 60 s with no acceptance (`XRR_JOIN_TRIAL_MS`, which covers a `HELLO` the host holds while
  its world is replaced) ends the trial and nothing else: the world, and any session it hosts or is a
  peer in, carries on. So does the world's unload before an answer (`XrrNetManager::end_objects`: a
  save load, a level change, a new game, or the menu's disconnect): an acceptance must not end a world
  started since †. `XrrLink::clear_handoff` (a session's end) keeps a trial's `HELLO` that is still
  waiting for the poll thread.
- On the acceptance it ends this process's own session if there is one (its peers get
  `SESSION_RESET`; its own host sees it leave), then `Console->Execute("disconnect")`. Once the menu's
  pump finds no level, `XrrLink::adopt_trial` moves the handle into `m_client` and latches the trial's
  LAN flag, `enter_session` runs, the `MCM_AUTHORITY` is enqueued, `receive_peer` drains the rest in
  order with their receive times: from here it is a join from the menu, a plain boot. The host's
  `SHOW_START` has usually arrived during the disconnect, so that same tick answers the connect and
  opens the faction screen before the menu could raise the box.
- `adopt_trial` sets `m_client` before it releases `m_trial`, and the close callback tries `m_trial`
  first, so a close racing the hand-off lands on exactly one of them.
- A loss after the acceptance has no world to tip in: it goes to `m_pending_error` for the menu.

The trial's tips are raised in C++, through `xrr_receive_game_news` (`net/xrr_rpc_world.cpp`), styled
as `news_manager.send_tip` would: connecting (`st_xrr_join_trial_connecting`), failed
(`st_xrr_join_trial_failed` with the token translated; the world is kept) and refused
(`st_xrr_join_world_loading`); the acceptance itself raises nothing. A mod that overrides `send_tip`
does not restyle them. A newer join replaces a running trial (`cancel_join_trial`), at the menu too. Behind the solo ESC menu, which takes
the level out of `seqFrame`, the menu's pump reads the Steam join and services the trial †. An existing
session's moves never join: the fresh rejoin and the DETACH rebuild keep the link, and the auto-rejoin
and the test runner's reconnect run at the menu. `tests/join_trial_keeps_world.lua` † drives a trial
whose connect fails, with nothing listening at the address. A trial starts from the Steam overlay,
from `Connect` in a script, or from the solo ESC menu's Connect †: `modxml_xrr_main_menu.script` adds
the button to `menu_main_single` as well as the main-menu lists. With a level present,
`xrr_menu.script`'s `OnMsgYes` first asks for confirmation (`st_xrr_join_trial_confirm`: unsaved
progress is lost, and the session this world hosts or joins ends), then calls `Connect`, which
returns whether a join is under way. The menu closes only when a trial started; otherwise the
invalid-address box shows. The dead actor's menu (`menu_main_single_dead`) offers none. A Steam
overlay join from a world asks the same question from C++ †: `XrrNetManager::ask_join_from_world`
shows a `CUIMessageBoxEx` yes/no box and parks the host; `on_join_question_yes` starts the trial, and
`end_objects` drops an unanswered question with the world.

**A world started under a peer session ends it.** The connecting box takes the menu's mouse and keys
(`CDialogHolder::IR_UIOnKeyboardPress` serves only the top dialog), but not the console
(`CMainMenu::IR_OnKeyboardPress` opens it ahead of the dialogs), and a
Steam join served while a sub-dialog hides the menu raises no box until the menu returns, so the
load dialog's save or `UINewGame`'s Start can still begin a world. The link can take the transport's
initial-connect timeout to come up (`k_ESteamNetworkingConfig_TimeoutInitial`, which xrRazom leaves at
the library default), and after that the peer waits at the
faction screen for as long as the player stays there. Every peer boot enters `Booting` before its world
starts (`handle_load_level`, `consume_pending_auto_rejoin`), so `xrr_await_world_cut`
(`net/xrr_net_level_change.cpp`), the first loading event of every world, ends a peer session whose
phase is not `booting()` before any server exists: it logs `a world is starting with no LOAD_LEVEL
behind it — the peer session ends` and the world boots solo †. The same holds for a joined peer that
starts a world from the console †. The host sees the peer leave.

**A peer's menu has no saves.** `btn_save` / `btn_load` are greyed on a peer in game and their handlers
return; "Last save" sends `SendPeerLoadLastSaveRequest()` (see [Saves](#saves)).

**Quit ends the session first.** `OnMessageQuitGame` / `OnMessageQuitWin` call `EndSession` (under
`pcall`) before the base body, so the other side sees an application close, not a timeout.

**Any other disconnect ends it too, on either side.** Every co-op exit leaves the live world (fresh
rejoin, ChangeLevel on either side, `SESSION_RESET`) or ends the session (the menu exits, a session
loss, an accepted join trial) before its `disconnect`, so it takes the world Down first. The one
exception is a host save load, which keeps the world live until the unload; its
`XrrHostTransition` phase is SaveLoading from the load gate on. Any other world not Down (live, or
still entering) in `CLevel::net_Stop` is going down under a mod's bare `disconnect`, such as GAMMA's
BusyHands "Return to Main Menu": `XrrNetManager::on_level_net_stop` ends the session there, while the
level stands (`tests/peer_bare_disconnect.lua`). On the host that sends `SESSION_RESET`, so its peers
leave as on a menu quit †. A console `quit` takes the same path. Not covered: a same-level `load`
never reaches `net_Stop`, so BusyHands' "load tempsave" is not seen; and a host bare `disconnect`
inside a save-loaded world before its first update is taken for the load.

## Connect: the HELLO checks

1. **Peer:** the GNS connection comes up. The link's poll thread sends `HELLO` (protocol version,
   message-table fingerprint, config fingerprint and per-file manifest, task-ltx crc, world
   fingerprint, the persisted LAN id, nickname, mod version).
2. **Host:** `xrr_on_hello_received` (`net/xrr_net_handshake.cpp`) takes it inline, at the pull, and
   answers it only when it can serve the joiner from a live world that nothing is replacing †. The
   answer is built from the live world (level, actor, PeerDb, id generator and leases), so
   `hello_wait_reason` holds the `HELLO` while a host transition or a host save load is in flight
   (`XrrHostTransition::settled` is false: phase `Transitioning` or `SaveLoading`), while there is no
   live level, or under the test hook `xrr_test_hold_hello 1` (registered only under `-xrr_test` /
   `-xrr_suite`). A held `HELLO` keeps its connection open and is logged `HELLO held: conn=… — <reason>`;
   one per connection, a second replacing the first; the list has a session lifetime.
   `xrr_release_held_hellos`, at the top of `XrrNetManager::pull_inbound_messages`, answers every held
   one once the host can (`HELLO released: … the host's world is live`), ahead of anything its
   connection sent since; `xrr_drop_held_hello`, in the disconnect drain, drops one whose connection
   closed. The answer runs the checks below in order. A failed check closes the connection with a
   reason string, which the peer's menu shows through `PendingError()`.
3. **Host:** on success it adds the peer, creates or reuses its PeerDb record
   (`peer_db().ensure(nick, …)`, see [the nickname is the identity](#the-nickname-is-the-identity)),
   sends the MCM snapshot (`XrrMcmSync::send_snapshot`, see [the MCM overlay](#the-mcm-overlay)), then
   calls Lua `OnPlayerConnected`. Every reject but the unreadable and repeated-`HELLO` cases also queues a host
   [join notice](#join-notices).

| Check | Reason string | Why |
|---|---|---|
| Payload past the type byte † | `ui_xrr_version_mismatch` | Only a broken or skewed build sends an empty `HELLO`. No join notice |
| First byte = `XRR_PROTOCOL_VERSION` | `ui_xrr_version_mismatch` | The rest of `HELLO` is the other build's wire format, so nothing else is read first |
| Readable to the end of the manifest † | `ui_xrr_version_mismatch` | Past a matching protocol byte, only a skewed build sends a `HELLO` that does not parse. No join notice |
| Message-table fingerprint (`xrr_msg_table_fingerprint`) | `ui_xrr_version_mismatch` | The slots are numbered by row order in `net/xrr_msg_table.h`; a different table numbers them differently |
| Mod version, build tag included (`XRR_MOD_VERSION`: `1.6`, `1.6-rc.2`, `1.6-dev.<commit>`, `1.6-local.<commit>`) † | `ui_xrr_version_mismatch` | Builds of one protocol can still differ in code; only identical builds play together. Not waived by `xrr_skip_mod_check` |
| Config fingerprint (`xrr_local_config_fingerprint`) | `ui_xrr_mods_mismatch` | A different mod set behaves differently. Waived by the host's `xrr_skip_mod_check`, which logs the session as unsupported |
| Task-ltx crc (`XrrPstorEssentials::sections_crc`) | `ui_xrr_mods_mismatch` | The task ltx is read outside `pSettings`, and it decides which pstor keys are the host's |
| World fingerprint (`xrr_local_spawn_fingerprint`): the all.spawn header, spawn overlays and level packs, `game.ltx`'s level rows | `ui_xrr_world_mismatch` | The peer builds its world from the host's rows at the host's ids; a different spawn graph cannot hold them |
| LAN id ≠ the host's own | `ui_xrr_duplicate_identity` | A cloned install copies `appdata\xrrazom_lan_id.bin`; accepted, it would hang on the connecting screen |
| LAN id not already connected | none: the `HELLO` is ignored, the connection stays | A repeated `HELLO` from a known peer is not a new player |
| Peer count < `xrr_max_players` (1–4) | `ui_xrr_session_full` | `xrr_max_players` does not count the host |
| Nickname non-empty and already in the form `xrr_sanitize_player_name` gives (`sync/xrr_rename_sync.cpp`: no `%` or `"`, trimmed, ≤ 63 B) † | `ui_xrr_nickname_taken` | A trailing space would pass the taken check below and open a look-alike PeerDb record. The peer sanitizes in `set_nickname`, so only a hand-edited install trips it; the host never rewrites a name |
| Nickname not taken by a connected peer or the host, case-insensitive | `ui_xrr_nickname_taken` | PeerDb keys a player's record by nickname |

**The config fingerprint is a CRC over the merged `pSettings`,** minus the per-install
`[string_table]` section, plus the load-time script rewrites. It is computed once, after engine init.
Each `xrr_rewrites\*.ltx` folds in by name and the crc of its parsed ini (`xrr_crc_ini`,
`net/xrr_net_handshake.cpp`), so line endings and comments do not count.

**A config mismatch names the files.** On a mismatch the host logs a diff and sends its manifest back
as `HELLO_MODS_DIFF` (a `u8` kind + the manifest), lingering so the message flushes before the close. It
sends the same when `xrr_skip_mod_check` waives the check, without closing. The peer handles that
message inline too and logs the same diff, headed "host rejected the join" or "host WAIVED the mod
check".

**A world mismatch names both fingerprints.** The host sends the same message with the world kind and
its spawn fingerprint in place of a manifest, and lingers as for a config rejection. The peer logs
"host rejected the join: world … mismatch (here=… host=…)". Each install's own breakdown (the all.spawn
header crc, spawn points, levels) is its `spawn fingerprint:` line at boot. The kinds are `XRR_DIFF_*`
in `net/xrr_net_handshake.cpp` †.

The manifest comes from the ini loader's own record of each file it opened
(`CInifile::record_loaded_file`, `src/xrCore/Xr_ini.cpp`), called from `CInifile::Load` and
`CInifile::loadFile`, so every `#include` and DLTX `mod_*` file is in it. Only `pSettings` records:
`CInifile::s_record_loaded_files` is set around its construction in `InitSettings` and
`reload_system_ini`, and every other ini skips the work:
- Each entry is the config-relative lowercase path and the crc32 of the opened bytes with every `0x0D`
  skipped. `localization.ltx` is left out, since the display language is per install.
- The rewrite files are appended as `xrr_rewrites\<name>.ltx` with the parsed crc the fingerprint folds,
  so a rewrite-only difference names its file.
- The record has no bridge guard: `pSettings` loads at engine init, before any session, and the record
  is a read-only side table.
- A cache-served `CInifile` (DLTX `CachedData`) returns before `Load` and has an empty record.
  `pSettings` is always a full load.
- The reader (`xrr_read_config_manifest`, `net/xrr_net_handshake.cpp`) treats the manifest as untrusted
  pre-auth input: it caps the count at 65535, reserves only what the bytes can hold, and re-sorts.

`xrr_log_config_manifest_diff` merge-walks both sorted lists. A `DIFFERS` line carries both crcs, an
`ONLY HERE` line the local crc; both add the local size, loaded path and archive. A `NOT HERE` line
carries only the remote crc: the file is not local. The diff stops at 60 lines ("... and N more") and
ends with a summary, `cfg-diff vs <side>: N differ, N missing here, N extra here (…)`. The archive is
looked up on the lowercased path, because `FS.exist` does not fold case as `r_open` does; unfolded, an
archived file reads as loose.

The archive answers the usual objection ("I hashed that file and it is identical"): the player may
have hashed an MO2 folder copy the engine never loads.

**The world check reads the all.spawn header raw.** `CALifeSpawnHeader::load` asserts on a version mismatch,
which is the very case being checked. If either side cannot read all.spawn, the check is skipped
and logged, not failed.

### The nickname is the identity

**PeerDb keys a player by lowercased nickname** (`XrrPeerDb::to_lower`, `player/xrr_peer_db.cpp`).
`HELLO` accept calls `peer_db().ensure(nick, netid)`: an offline record under that name is reused and
marked connected, which is how a reconnect gets its character back. The join check does not look at
offline records.

**A mid-session rename goes through the host.** The name is the console variable `xrr_player_name`.
On a change, `xrr_settings_on_player_name_changed` (`core/xrr_settings.cpp`):
- out of session sets the nickname directly (`""` becomes `"Player"`);
- in session before the join completes rolls the cvar back to the name in use;
- otherwise sends `PLAYER_NAME_CHANGE` `REQUEST` (`xrr_request_name_change`, `sync/xrr_rename_sync.cpp`).

The host (`host_apply_name_change`) takes the requester from the connection and drops a request from a
peer that is not ready. It sanitizes the name (strips `%` and `"`, trims, caps at 63 bytes; empty is
invalid), then checks collisions more strictly than `HELLO`: a case-only change of one's own name is
fine; another connected peer, the host's name, or any PeerDb record, offline included, rejects
(`XrrNameChangeReason`). On accept it re-keys the record (`XrrPeerDb::rename`, payload intact),
renames the avatar's live and CSE names, sends `NOTIFY` (netid, old, new) to every ready peer and fires
`OnNameChanged`. A host self-rename changes only its own nickname and actor; the host has no PeerDb
record.

The renamed peer persists the accepted name into its cvar, so the next `HELLO` carries it; a `REJECT`
rolls the cvar back. Lua: `OnNameChanged(netid_str, old, new, is_self)` and
`OnNameRejected(reason, attempted)` (`xrr_net_client.script`) show the notices; the host also re-keys
companion leaders (`xrr_patch_companions.rename_leader`). The sidecar takes the new key at the next
save.

## Join

### Known player or new character

**Host: `OnPlayerConnected` (`xrr_net_server.script`) routes by PeerDb,** when the host is in a level
(not `fake_start`). It asks `XrrPlayers():HasPeerData(nick)`:
- **Known nickname:** `SendLoadLevel`, with the faction PeerDb holds. The destination is the player's
  saved position if it is on this level, else the host actor's (`lua_players_send_load_level`,
  `net/xrr_net_script.cpp`), so a peer always joins on the host's level. The peer gets its stored
  character back.
- **New nickname:** `SendShowStart` with the story-mode flag and the host's economy difficulty tier.

Either way the host's campfire, survival, agony and warfare modes ride `WORLD_CREATE` as a bitmask
of what the host's own `Is*Mode()` predicates answer (`sync/xrr_world_modes.cpp`). The peer writes them
into `get_state()` at the world step (`xrr_apply_world_create`), ahead of the actor binder's
`on_game_load` ([vanilla-game-logic.md](../engine/vanilla-game-logic.md#new-game-modes)). Azazel, the
timer and ironman are forced off there, also when the byte is unreadable. Every matching
`[character_creation]` key is cleared too: the predicates read it ahead of state, and a leftover from
the peer's own last new game would win. Warfare's PDA commander menus are dropped on a peer
(`xrr_patch_warfare.script`); the Survival start's −5000 is handled by the goodwill path
([player_sync.md](player_sync.md#goodwill-and-relations)).

**Peer: `SHOW_START` opens the faction screen.** `handle_show_start` (`net/xrr_rpc_join.cpp`) keeps the
destination in C++ (`pending_join()`), writes the game-mode flags into `axr_main.config`, and opens the
faction screen ([C++ and Lua](#c-and-lua) explains how it reaches the menu). When the player confirms,
the screen sends `XrrPlayers():SendCharacterSelect(faction, money, items)` (`xrr_ui_peer_faction.script`).

**Host: `PEER_CHARACTER_SELECT` builds the character.** `handle_peer_character_select`
(`net/xrr_rpc_join.cpp`) writes the authoritative `PeerPlayerData` into PeerDb:
- faction (default `stalker`), money, `has_character = true`;
- every chosen item in the ruck, condition 1.0, unslotted;
- a firearm's magazine full: `ammo_elapsed = ammo_mag_size`;
- item keys from `0x10000` up. They sit above every u16 id, so the bundle serve mints a real id for
  each instead of colliding with one.

It then answers with the same `LOAD_LEVEL` a known player gets. So after character select there is one
join path.

**The peer never runs vanilla single-player setup.** `xrr_patch_client` stubs the new-game equipment
step. The host grants the starter items a mod adds there to the avatar (`fire_peer_new_character`,
`net/xrr_rpc_join.cpp`). The community comes from `xrr_callbacks.on_game_load` through
`XrrNet():PendingJoinFaction()`.

**A peer still on the faction screen is outside the world.** A host transition sends it no
`LOAD_LEVEL`, and a host save load keeps it connected (see [the host's save load](#the-hosts-save-load)).
Its character select is built against whatever world the host has when it arrives. One that
arrives while a host transition or save load is replacing the world (`XrrHostTransition` not
`settled()`) is held in the deferred `CLIENT_READY` queue and replayed once the new world is live,
so its cut and lease come from that world †.

### One ordered stream

The host's `LOAD_LEVEL` sender, `xrr_level_send_load_level` → `xrr_level_send_world_create`
(`net/xrr_net_send_level.cpp`), writes one reliable stream to the peer. The order is the contract:

1. `LOAD_LEVEL`: the destination only (level, vertices, position, yaw) and the load kind.
2. The world cut (`WORLD_ROWS`), on boots that need one
   ([when a cut is made](world_sync_overview.md#a-join-end-to-end)). From here the peer is
   world-subscribed.
3. `WORLD_CREATE`: the first id lease, the host clock and time factor, faction, health, the host's
   new-game modes, the peer's m_data blob, and its gear bundle from PeerDb (money, inventory,
   equipped sections, active slot, quickslots, lights).
4. The actor snapshot (`xrr_send_actor_snapshot`, `sync/xrr_join_sync.cpp`): info portions, NPC infos,
   the host's essential actor pstor, the peer's own pstor from PeerDb, then `PEER_PSTOR` `SNAPSHOT_END`.
   Stream order is precedence. The host's essentials overwrite those keys in the pstor the peer
   already has. The peer's own keys follow; they are a disjoint set.

**Health is sent as stored, 0 included.** 0 marks death, so a dead peer does not come back alive by
rejoining. The actor still spawns at 0.01 hp or more (`xrr_seed_join_health`,
`net/xrr_net_level_change.cpp`), so its first update runs and the held state replays;
`XrrNetManager::tick_peer_world_entry` then kills it at world-live through the ordinary `Die()`.

**A peer entry has three holds.** The *boot hold* keeps the load going until the host's data is in;
the *actor-state hold* parks actor-scoped messages until the first update; the
[load-screen hold](#the-load-screen-hold) keeps the load image up until the join bulk has landed.

**Peer: the boot waits on the loading screen, never at the menu.** `handle_load_level` starts the boot.
The boot pulls the cut itself before `net_start1` (`CLevel::xrr_net_start_await_cut`), then holds in
`CLevel::xrr_net_start_hold` until `WORLD_CREATE` and the snapshot land
([the loading-screen pump](../engine/networking.md#the-inbound-queue-and-the-dispatch-pumps)):
- Every `LOAD_LEVEL` arms both waits (`arm_await_bundle`): `WORLD_CREATE` clears one, and
  `SNAPSHOT_END` clears the other where it is *held* (`dispatch_typed`, `net/xrr_net_rpc.cpp`), not
  where its handler runs. The handler runs at the replay, which needs the first update the hold blocks.
- One real-time ceiling covers both: 180 s (`XRR_AWAIT_BUNDLE_MS`, `net/xrr_rpc_join.cpp`, on
  `TimerAsync` because `dwTimeGlobal` is frozen in the pump). Expiry shows `ui_xrr_gear_bundle_timeout`
  and requests a session reset; a lost connection or a `SESSION_RESET` aborts the same way
  (`boot_abort_reason`).
- A `WORLD_CREATE` with no boot in flight is discarded (`handle_world_create`), so its stash cannot leak
  into the next world.

An abort of the hold after the connect frees only the server half. Never call `net_Stop()` before the
client has connected: `remove_objects` reaches `GameID()` through the still-null client game.

**A move that arrives mid-boot waits for that boot.** A `LOAD_LEVEL` that reaches a peer while a boot is
in flight is deferred, and the actor-state messages behind it go into the deferred queue with it, not
into the hold: they belong to the next world (`dispatch_typed`). Two outcomes:
- A boot that builds from a cut and finds the newer `LOAD_LEVEL` while it awaits the cut aborts
  (`boot_abort_superseded`, from `xrr_await_world_cut`): it requeues the newest held `LOAD_LEVEL` and
  what followed it, drops the held actor state and the pending cut, and returns to the menu, whose join
  pump starts the newer boot.
- Any other boot proceeds. Once its world is live, `replay_deferred_load_level`
  (`net/xrr_net_manager.cpp`) runs only the newest held `LOAD_LEVEL` and what followed it, and drops the
  earlier ones.

**Peer: gear and m_data land at world creation, not at world ready.** `xrr_apply_world_create`
(`net/xrr_net_level_change.cpp`) applies them in the world step, before the inventory spawns, because
`actor_item_to_slot` fires for every slotted item as it spawns
([lua-script-env.md](../engine/lua-script-env.md#engine-lifecycle-points-seen-from-lua)). An empty set of
quickslots is skipped: a fresh character ships all-empty slots, which would wipe `actor.ltx`'s F1–F4
defaults (`xrr_rpc_join.cpp`). The m_data apply in detail: [the peer's m_data](#the-peers-m_data).

**Peer: actor-scoped state waits for the first update.** The snapshot's messages are held until the
actor binder's first update and replayed then
([the actor-state hold](../engine/networking.md#the-inbound-queue-and-the-dispatch-pumps)). What the
session adds to that hold:
- **Deltas reach a joining peer.** `send_info_portion` / `send_info_portion_disabled`
  (`net/xrr_rpc_join.cpp`) route with `include_joining=true`, so a give or disable on the host during
  the peer's load is held and replays in order after the snapshot; none is lost.
- **Lifetime.** A level teardown does not clear the hold (it runs inside the boot the hold
  outlives); `XrrWorldEntry::reset()` does, at session end. Every dispatched `LOAD_LEVEL` drops it,
  since the snapshot behind it covers the held state (see
  [the three branches](#load_level-and-its-three-branches)), and so does a superseded boot †.

**Peer → host: `CLIENT_READY`, then the join bulk.** `handle_client_ready` re-takes the peer's
recorded gear ids, grants a lease only if the peer has none (`WORLD_CREATE` normally carried it), and
runs `XrrPlayerManager::sync_join_all` (`player/xrr_player_manager.cpp`). Its two phases, the creature
bulk and `JOIN_BULK_COMPLETE` are in [a join, end to end](world_sync_overview.md#a-join-end-to-end).

### The load-screen hold

**Peer: "press any key" waits for the join bulk.** `CGamePersistent::game_loaded` returns at once
while `xrr_should_hold_load()` holds, so the load image stays until `JOIN_BULK_COMPLETE` has landed and
the mirror spawn queue has drained; the engine runs behind it
([threads-timing.md](../engine/threads-timing.md#the-level-loader)). Only a peer arms it:
`handle_load_level` enters the `Booting` phase on the fresh-rejoin and pre-game branches, and on the
ChangeLevel branch only once `lua_change_level` returned true, so a refused ChangeLevel never arms.
The hold is the set of phases `XrrWorldEntry::behind_load_screen()` names (`Booting`, `Superseded`,
`Hold`, `HoldJoined`, `HoldBulk`); the release enters `Live`, and a `LOAD_LEVEL` or `SESSION_RESET`
teardown and `reset` leave the set too. Every change of phase is one `[xrRazom][phase] entry` line
in the peer's log.

While it is up, the *shroud* seals the peer (`XrrNetManager::shroud_reconcile`, mechanism in
[threads-timing.md](../engine/threads-timing.md#the-level-loader)), and a level-changer touch is dropped, not deferred
(`xrr_intercept_level_change`): a queued request would fire a stale group transition at the release,
and stepping back into the changer re-triggers it.

**A peer's disconnect dismisses its prompt.** †`CLevel::net_Stop` (`Level_network.cpp`) runs
`CGamePersistent::DismissIntro` while `xrr_peer_world()` still holds, as vanilla stops `g_tutorial`
there. A prompt left alive outlives the level: `CGamePersistent::OnFrame` stops the load screen only
once `m_intro` is gone, so the load image draws over the main menu (seqRender priority 0, after the
menu's 4) while the menu holds input and no key reaches the prompt. The host quitting under a peer's
prompt reaches this, and so does a lost session during the hold: `end_session` releases the hold, so
`game_loaded` starts a prompt one frame before the `disconnect` time event runs. So does a host
transition: a peer at its prompt is live, so the barrier lets it through. `DismissIntro` unbinds
`update_game_loaded` first, so neither the next intro nor `OnLoadingScreenDismissed` fires. When it
dismissed one, `net_Stop` also stops the load screen, as the key press would. Left to `OnFrame`, that
stop lands inside the next load and arms the spawn antifreeze for it; the host transition then
crashed the peer in `CCustomZone::shedule_Update`
([threads-timing.md](../engine/threads-timing.md#the-level-loader)) †.

### Join notices

**The host gets a tip at each join stage.** All go through `deferred_tip` (`xrr_net_server.script`), a
one-tick `CreateTimeEvent` with a per-tip sequence number. `give_game_news` from RPC dispatch can run
inside `MapManager::Update`'s iteration and crash.

| Stage | Source | String |
|---|---|---|
| Connecting (host in a level) | `OnPlayerConnected` | `ui_xrr_join_loading` (known nickname) / `ui_xrr_join_creating` |
| Character picked | `handle_peer_character_select` → `OnJoinNotice(nick, "char", faction)` | `ui_xrr_join_char_picked` |
| Joined (the connection's first ready, `PeerInfo::ever_ready`) | `OnClientReady(netid, nick, first_ready)` | `ui_xrr_join_joined` |
| Rejected | each `HELLO` reject but an unreadable or repeated `HELLO` → `queue_join_notice(nick, "reject", <reason token>)`; no nickname → `ui_xrr_join_unknown_player`, translated on the host † | `ui_xrr_join_rejected` |
| Left | `OnPlayerDisconnected(netid, nick, was_ready)` | `ui_xrr_join_left` (was ready) / `ui_xrr_join_left_early` |
| Waiting | a refused host transition or save load ([the barrier](#who-starts-a-transition)) | `ui_xrr_waiting_for_player` |

`XrrNetManager::queue_join_notice` stores strings only (no netid crosses luabind as a number);
`fire_pending_join_notices` drains them into `OnJoinNotice` under `game_live`, and
`reset_session_flags` clears them.

## Ids in a session

The id model (one host generator, the claim, the lease, the wire sentinels) is in
[alife-objects-ids.md](../engine/alife-objects-ids.md#ids) and
[the claim](world_sync_objects.md#the-claim). What the session adds:

**The lease rides the join.** The first lease (`LEASE_INITIAL`, `core/xrr_id_space.h`) is in
`WORLD_CREATE`. Refills go `ID_LEASE_REFILL` → `ID_LEASE_GRANT`; the host reads the requester from the
connection, because a netid in a payload is only a claim.

**A peer's gear keeps its ids across rejoin, save load and transition.** PeerDb is the only record of
them. While the host's world lives, the host keeps those ids reserved in its generator, even while the
peer is away (`xrr_reserve_gear_ids_at_disconnect`, `sync/xrr_possession.cpp`), and re-takes them after
its own load (`xrr_reserve_gear_ids_after_load`). The bundle serves an item at its recorded id, and
re-keys it only when something else really owns that number.

**A first-select item has no id yet.** Its key is synthetic (from `0x10000`), and the serve mints the
real id.

## Moving the party

**Every player is on the host's level.** No player changes level alone: a peer's level changer asks
the host, and the host's transition moves the whole party. A peer is on another level only for a
moment, mid-transition or after a boot that lands on the wrong level, which is redirected (both
below). So "a peer on a level the host is not on" is not a scenario a feature has to handle: on the
host, whatever is near a peer is online (see
[online and offline](../engine/alife-objects-ids.md#online-and-offline)).

### `LOAD_LEVEL` and its three branches

Every host-directed move is a `LOAD_LEVEL`. Its role byte, `XrrLoadKind` (`net/xrr_net_level_change.h`), is
`XRR_LOAD_TRANSITION` or `XRR_LOAD_SAVE_LOAD_DETACH`. `handle_load_level` (`net/xrr_rpc_join.cpp`)
decides on `is_game_loaded()`, never `level.present()`, which is already true inside a boot:

| Peer is | Branch | What happens |
|---|---|---|
| Not in game yet | plain boot | `StartGame` from the menu; the stream above builds the world |
| In game, other level, `TRANSITION` | **cross-level reload** | A local vanilla `ChangeLevel` (`lua_change_level`): the engine's autosave and reload. No cut, no gear bundle; the peer keeps its own pstor. `WORLD_CREATE` and the snapshot still follow |
| In game, same level, or any `DETACH` | **fresh rejoin** | Engine `disconnect` only; `xrr_menu.script` `ConsumePendingAutoRejoin` → `StartGame`. The GNS link survives: no `end_session`, no new `HELLO`. A new-game boot, the world from the cut, gear rebuilt from PeerDb |

Why a same-level move is never a ChangeLevel is in
[gates around a transition](../engine/networking.md#gates-around-a-transition). A save load rebuilds
even across levels because a ChangeLevel keeps every id the peer ever minted, and those collide with
the gear ids of the host's freshly loaded world.

**In every peer boot the actor is placed before the level is set up.** `xrr_relocate_join_actor`
(`net/xrr_net_level_change.cpp`, called from `CALifeGraphRegistry::update`) seeds the actor onto the
`pending_join()` vertex before `setup_current_level`.

**The two in-game branches drop the queued messages that preceded `LOAD_LEVEL`** ([the `LOAD_LEVEL`
drop](../engine/networking.md#the-inbound-queue-and-the-dispatch-pumps)): the fresh rejoin all of them,
the cross-level reload all but the rows whose scope is `WORLD` (`net/xrr_msg_table.h`), which describe
the world it keeps (`tests/scope_survives_transition.lua`). The plain boot drops none. Every branch drops the held
actor-state messages: they describe the world it replaces, and a union snapshot could not undo a held
give, such as one a peer on the faction screen held across a host save load †. Every dispatched `LOAD_LEVEL`, of any
kind, first flushes the peer's pstor and m_data to the host (`xrr_dispatch_join_down`); the world end
in the handler then disarms both, whose channel state is world state (see
[Actor pstor and m_data](#actor-pstor-and-m_data)).

**A refused ChangeLevel rolls back.** If `lua_change_level` does not issue the change, the handler
clears the pending join and the await flags. Left armed, they would make the next changer contact
transition the peer alone, with `CLIENT_READY` suppressed. It also applies an empty m_data blob, so the
sweep re-arms on the level the peer stayed on: the transition's WORLD_CREATE is discarded with no boot
in flight (`tests/refused_change_level.lua`). Before it chose its branch the handler's `end_world`
has already ended every peer Level and World state (the level caches, the pending restore, the
id-space flags, the pstor reporter, the stash's parked adds, the role spots' tracking and parked
marks), and the handler has invalidated the stash and squad anchors. A refusal of a real
`LOAD_LEVEL` leaves the peer on a level the host is not on, never ready again, so nothing of that
world is still in use; the m_data re-arm is the one piece restored, for the `SendLoadLevel` case of
`tests/refused_change_level.lua`. When the
`LOAD_LEVEL` came from a host transition, `on_host_level_change` has also cleared the peer's ready and
live marks (`clear_ready`) and no `CLIENT_READY` follows, so `xrr_level_any_peer_in_flight` reports
that peer, and refuses every later host transition and save load, until it disconnects †
(`tests/refused_host_transition.lua` reproduces it by making `ChangeLevel` throw, and is expected to
fail). It is left unfixed: the refusal needs a Lua error inside `ChangeLevel`, which nothing is known
to raise. The peer's log shows the state as an entry phase that stops at
`Live -> LiveUnjoined (LOAD_LEVEL teardown)`.

**A boot that lands on the wrong level heals.** `handle_client_ready` answers a `CLIENT_READY` from a
level other than the host's with a `TRANSITION` `LOAD_LEVEL` to the host actor's position (PeerDb
faction and health, no bundle), at most 3 times (`XrrHostTransition::redirects`) and only for a peer
with a character; a matching ready resets the count. The redirected peer stays `Joining`, and the
`PEER_LIVE` of the world it is leaving is dropped (`handle_peer_live`), so the in-flight barrier holds
until the redirected world's `CLIENT_READY` and `PEER_LIVE` (`tests/redirect_keeps_barrier.lua`, on
the hold's replay path; a `PEER_LIVE` that follows an unheld redirect on its own is not run †). While
a host
save load's DETACH is outstanding for the peer, a `CLIENT_READY` from another level is stale and is
dropped instead (`host_client_ready_passes_discard`, `net/xrr_net_rpc.cpp`); one from `fake_start` still
redirects †. Two `fake_start` landings feed it:
- Connected: `on_local_actor_net_spawned` (`net/xrr_net_send_level.cpp`) normally suppresses
  `CLIENT_READY` while a join is pending, but sends it when the actor spawned on `fake_start` with a
  different target, so the host redirects.
- Session gone: `check_coop_boot_landing` (`net/xrr_net_manager.cpp`) consumes the co-op boot latch at
  game-live; on `fake_start` with no connection it clears the join target † and calls `OnCoopBootLost`
  (`ui_xrr_session_lost_during_load`, cleanup, `disconnect`). `XrrWorldEntry::reset` drops the latch
  when an auto-rejoin was only queued, so a later solo new game through `fake_start` is not taken for a
  lost session. A boot that aborts after the latch was armed (`boot_abort`,
  `net/xrr_net_level_change.cpp`) is not covered: the latch stays set through `end_session`, and the
  next solo new game is taken for a lost session once †.

**A fresh boot resets `game_statistics`' rank and reputation baselines to 0.** The first kill after a
rejoin would then pop "rank improved". `OnPeerProgressRestore` (`xrr_net_client.script`) re-baselines
with `check_for_rank_change(true)` and `check_for_reputation_change(true)`, after
`create_relations_tables()`.

### Who starts a transition

**The host's own transition moves everyone.** `on_host_level_change` sends each peer with a character
a `LOAD_LEVEL`, with a landing spot beside the host
([gates around a transition](../engine/networking.md#gates-around-a-transition) has the order). It
records the peer's `last_level` and `last_pos` first, because `change_level()`'s autosave runs before
the peer reports from the new level. A cross-level move sends no cut, no gear and no m_data; health
still rides `WORLD_CREATE`.

**A peer's level changer asks the host.** A changer contact on the peer goes out as
`PEER_LEVEL_REQUEST`; it is dropped while the peer's own load-screen hold is up. The host
(`xrr_level_handle_peer_request`) injects `M_CHANGE_LEVEL` and runs its own transition, which moves the
whole party as above.

**Nothing moves while a peer is still loading.** A peer is in flight while it is connected, has a
character in PeerDb and is not live, which takes its `CLIENT_READY` and then its `PEER_LIVE` for the
same world (`xrr_level_any_peer_in_flight`); a peer on the
faction screen never blocks. While one is, the host refuses its own transition and its own save load
(the two gates are in [gates around a transition](../engine/networking.md#gates-around-a-transition)),
and a peer's `PEER_LEVEL_REQUEST` (`xrr_level_handle_peer_request`) is refused too: the requester gets
`PEER_SCREEN_MSG` kind 2 (`XRR_SCREEN_TRANSITION_WAIT`) with the waiting nickname, and
`OnPeerScreenMsg` shows `st_xrr_transition_waiting` in the peer's own locale. A peer's load request is
refused the same way, with kind 4 (below). The level request's other two refusals answer nothing: a
request while a transition or a host save load is already in flight (`!XrrHostTransition::settled`,
logged `level change or save load already in flight — dropped`) is carried by that transition's
`LOAD_LEVEL`, or by the save load's `DETACH` †, and a game vertex out of range is unreachable from an
unmodified client. Both log on the host.

**`PEER_LIVE` is sent at the peer's first live tick.** `send_peer_live_if_settled` runs in
`XrrNetManager::update`'s `game_live` block once per live world, when the gear restore has
settled or the actor is dead; a failed send leaves `m_live_sent` clear, so it is retried on each live
tick †. It does not wait for `JOIN_PRE_COMPLETE`, nor for the load-screen hold to
release. A `LOAD_LEVEL` replayed earlier in the same tick ends the block: `game_live` is re-tested
after `replay_deferred_load_level`, so the peer never reports live for the world it is leaving †. On
the host a peer is live only behind its `CLIENT_READY` (`Joining` → `Ready` → `Live`,
`XrrPlayerManager::mark_live`). A `PEER_LIVE` whose sender's `CLIENT_READY` is held (the m_data
prime, or the test hold in `host_holds_client_ready`) is held behind it in the same list and replayed
right after it (`dispatch_typed`, `XrrNetManager::replay_deferred_client_ready`); a `PEER_LIVE` from any
other peer that is not ready, such as one whose `CLIENT_READY` was just redirected, is dropped with
`PEER_LIVE from peer … dropped — not ready in this world` and runs none of the handler's side effects
(`handle_peer_live`: music, `fire_peer_new_character`). `tests/peer_live_held_with_ready.lua`
covers the held case. Starter items need the avatar online (`fire_peer_new_character`): a `PEER_LIVE`
replayed in the frame of its `CLIENT_READY` finds the avatar spawned but not yet online, so
`fresh_character` stays set and the items wait for the next world entry †, as they do when a
`PEER_LIVE` is dropped.

A refused host transition or save load also queues a "waiting" [join notice](#join-notices) on the
host; a refused peer request answers only the requester. The state clears on `PEER_LIVE` or when GNS
times the peer out.

On the other machines a transition shows a fade and `level.disable_input()` from `xrr_patch_common`'s
`OnTransitionPending`, with a 15 s real-time backstop and `OnTransitionCancel` on a refusal.
The notice goes out at the Lua accept, before the request reaches any barrier: the host relays a
peer's notice and fades itself (`handle_transition_pending`, `net/xrr_rpc_join.cpp`), and every send
sets the host's latch (`XrrHostTransition::mark_notice_sent`), recording whose accept raised it: the
peer's connection, or none for the host's own. A refusal consumes the latch and, if a notice was out,
sends the cancel: `xrr_level_change_refused` for the host's own change, whoever raised the latch;
`handle_peer_level_request` for a peer's request, which also lifts the host's own fade, but only when
that requester raised the latch (`consume_notice_sent_by`) †. A travel accept reaches its change
level 3 s after its notice (`ChangeLevel` with an animation, `ui_sr_teleport`'s `OnMsgOk`), so in
that window another player's refused request leaves the notice standing for the transition still to
come †. The cancel is one broadcast, so when two players' accepts overlap only the latest raiser's
refusal retracts it, and that un-fades both †. A peer request refused because a transition is already
in flight only clears the latch, whoever raised it, since the reload follows anyway. After an accepted
peer request the host's relay re-latches, and is consumed at once,
so the next transition still announces itself (`tests/peer_transition_latch.lua`) †.

### Routes

**A peer must know the host's opened routes, or its own UI refuses them.** "Unknown path"
(`st_route_unknown`) comes from vanilla `ui_sr_teleport`, which checks
`alife_storage_manager.get_state().opened_routes`, `txr_routes.scan_route(name)` or the `routes_<name>`
pstor var. That check runs locally on the peer, before any request reaches the host. So the routes
replicate (`sync/xrr_route_sync.*`, `xrr_patch_routes.script`):
- `JOIN_ROUTES` in Phase B carries the `opened_routes` flag and the discovered pairs;
- `ROUTE_OPENED` relays each newly opened pair any to any; `xrr_patch_routes` wraps
  `txr_routes.open_route` to send it. The message carries a per-pair `no_msg` flag, and the receiver
  honours the silence. The wrap sends only when `open_route` will add a missing spot
  (`route_has_closed_spot`), so a re-open of a known route is not relayed †.

Two details:
- A route's PDA spot is added by `se_restrictor:on_register` at the peer's game load, before the flag
  arrives. So a bulk with `opened_routes` set also opens every connected route locally; the topology is
  static on both machines.
- The apply path calls the saved original `open_route`, never the wrapper, so an applied route never
  re-announces.

### The host's save load

`xrr_host_save_load_refused` → `xrr_on_host_save_load` → `xrr_level_on_host_save_load` (`net/xrr_net_level_change.cpp`) runs on
every host load:
1. It arms the host menu block (`xrr_arm_host_menu_block`). See below.
2. It reads PeerDb from the save's sidecar.
3. For each peer: a peer in the sidecar gets a `DETACH` `LOAD_LEVEL`, at its saved position if that was
   on the loaded level, else at the save's actor position. The loaded level is the one holding the
   actor's saved game vertex, which is what the engine loads, never the save header's level: a
   transition autosave's header names the level being left (U35 in `docs/mt/upstream/known_defects.md`).
   A peer not in the sidecar gets `SESSION_RESET`, unless it
   is still on the faction screen, which is kept. The host unregisters it right after the send
   (`XrrNetManager::unregister_peer`, the disconnect drain's teardown: avatar, NPC locks, seat,
   squad and focus state, lease, roster, Lua `OnPlayerDisconnected`), in the world being left and
   ahead of the `DETACH`es, so the detached peers see it leave that world. Its link is left open
   for the reset to arrive; the peer closes it, and that close drains as `(unregistered)`. Left to
   the close, the unregister would land in the loaded world, re-reserving its lease there
   (`save_load_resets_peer.lua`, run). Its messages until the close are dropped without a line:
   the host notes the connection (`XrrPlayerManager::note_sent_away`, kept until a new peer takes
   the handle or the session ends), so `dispatch_typed`'s once-per-type "sender has no player
   record" line stays for a sender the host did not send away †. A dead peer's connection ends at the transport's timeout; a
   live one that never closes keeps it, every message dropped, until the host's session end closes
   the listen socket †.
4. It clears every peer's ready and world flags: each gets a fresh cut once the save is loaded.
   Every message a detached peer sends is dropped until its `CLIENT_READY` for the loaded world
   (`begin_report_discard`). The peer's flush at the `LOAD_LEVEL`, any report in flight and any
   request it made describe the discarded world, whose ids and record the load replaced; of the
   session-scoped ones, a chat line, a map mark request and a tag in flight are dropped without an
   answer. The drop
   is one check in `dispatch_typed` (`net/xrr_net_rpc.cpp`), behind the `CLIENT_READY` branch, so no
   host handler runs for that peer meanwhile; `CLIENT_READY` is the only type that passes. Two
   places end the discard: `host_client_ready_passes_discard` at the `CLIENT_READY` for the loaded
   level, and `handle_client_ready` (`net/xrr_rpc_join.cpp`) when the peer becomes ready off the
   loaded level (a `fake_start` landing the redirect limit left where it is). Each logs how many
   messages were dropped. The count leaves out the peer's streams (`PLAYER_STATE` and
   the other samples in `is_stream_sample`): they are dropped too, but the next sample supersedes
   one, so `drop_report(netid, counted)` does not count them. The one check
   is run by `stale_requests_after_save_load.lua` (host + one peer), not by eye †;
   `save_load_discards_items.lua` covers the item intents and `PLAYER_INVENTORY`. The loaded
   world's own messages come after the `CLIENT_READY`, which the peer sends at its actor's
   `net_Spawn`, ahead of the actor's items and of its `PEER_LIVE`. What the peer's scripts send from
   `on_game_load` is not one of them: it fires inside that `net_Spawn`, ahead of the `CLIENT_READY`,
   so after a host save load those sends are dropped † (send from `actor_on_first_update`). The host's join pump keeps that
   peer's join-flow messages in wire order behind the `CLIENT_READY` (`keeps_wire_order`;
   `tools/xrr_test/tests/save_load_cut.lua`).
5. After the host's own a-life load, `xrr_level_flush_save_load_notify` sends each peer's
   `WORLD_CREATE` and actor snapshot. It waits until then because the bundle's ids must come from the
   loaded world's generator. The host's actor does not exist yet; `xrr_get_actor_pstor`
   (`xrr_core.script`) falls back to the loaded save's `game_object[0].pstor_all`, and the other
   collectors read the registry and PeerDb. A detached peer the reloaded PeerDb lacks gets
   `SESSION_RESET` instead and is unregistered there, as in step 3 †. The flush first runs
   `drain_pending_disconnects`, so a peer whose close drained before it, whether in the frames
   before the teardown or during the load, has no entry: `unregister_peer` drops it from the queue
   (`XrrHostTransition::forget_save_load_notify`), and no cut and no lease are served to it
   (`peer_drops_during_host_load.lua`). Known gap: a close the poll thread reports after the flush
   is still served; its cut's send fails, or its lease is freed at the next frame's drain.

**The save load has its own transition phase** †. Once `xrr_host_save_load_refused` lets a named load
through, it runs `xrr_on_host_save_load` and then `XrrHostTransition::begin_save_load`, entering
`SaveLoading`; the loaded world going live (`on_level_live`) or session end returns it to `Steady`.
The host's live state stays up until the teardown's `XrrNetManager::end_objects` takes it down, so
from there to the loaded world's first scheduler pass the host is not live: a peer's `CLIENT_READY`, like every message
that is not join-flow, waits in its queue, and a held `HELLO` waits on both the phase and the flag †. The
phase cannot outlive a load that did not happen: the console load commands
(`CCC_ALifeLoadFrom`, `CCC_LoadLastSave`, `console_commands.cpp`) vet the save before `M_LOAD_GAME` is
sent, and past the gate `CLevel::ClientReceive` (`Level_network_messages.cpp`) always tears the world
down, through a same-level `Game:QuickLoad` or otherwise `MakeReconnect`. While the phase holds, a
`HELLO` is held and a `PEER_LEVEL_REQUEST` is dropped.

A peer's "Load Last Save" (`handle_peer_load_last_save_request`, `net/xrr_net_rpc.cpp`) arms the menu
block, runs `main_menu off`, then `load_last_save`.

With no peers connected it still reloads PeerDb from the sidecar. Otherwise the next joiner would be
routed by the discarded world's records.

**The host menu stays shut during the load.** `CMainMenu::Activate(true)` returns while
`xrr_host_menu_blocked()` holds (`MainMenu.cpp`): from the arm until `game_loaded`, at most 30 s.
A menu opened mid-load is built on the Lua VM the load replaces, and rides into the loaded game with
freed state. Two openers reach that window: a dead host pressing Space, and the game-over tutorial's
on-stop, which runs `main_menu on`. Vanilla never meets them, because in single player the menu
pauses the game; co-op does not pause. Do not null-check the dialog in `MainMenu.cpp`: that hides the
crash and keeps the frozen state. The test: in a session, let the host die, then load while
"game over" shows. Expect a clean load and a working `disconnect`.

## Saves

**The host owns saves.** A peer makes no saves of its own except a crash save (below), and never loads the
host's ([Decisions](#decisions-that-stand)).

**Vanilla (Modded Exes): a fatal error writes a crash save, on a peer too.** `xrDebug::backend` (`xrDebugNew.cpp`;
asserts and Lua fatals) runs `crash_saving::save` first (`crash_save`, on by default). `_save_impl`
(`Level.cpp`) sends `M_SAVE_GAME` for `fatal_ctd_save_N` on the asserting thread, past the peer gate in
`CCC_ALifeSave::Execute`; on the host it runs `xrr_on_alife_save` and so writes the PeerDb sidecar †. It is
armed when the load screen is dismissed (`CGamePersistent`) and disarmed by the local actor's
`CActor::net_Destroy`; an avatar's leaves it armed.

**A peer's save is a request, gated twice.** A peer's F5 or save-dialog save first runs the peer's own
`on_before_save_input` chain (`level_input`, `ui_main_menu`). Its last handler, a
`RegisterScriptCallbackPost` in `xrr_callbacks.script`, vetoes while the host's
`allow_peer_save_load` rule (read through `session_rule`) is off and logs
`peer save request not sent` †. Whatever reaches `CCC_ALifeSave::Execute`
(`console_commands.cpp`) on a peer (those, F6, or a mod's `exec_console_cmd("save …")`, which runs no
chain) sends `PEER_QUICKSAVE_REQUEST` (empty: the host answers the sending connection) and
returns. The host (`handle_peer_quicksave_request`, `net/xrr_net_rpc.cpp`):
1. `check_peer_save_load_allowed`: its `xrr_allow_peer_save_load`, then a 3 s cooldown shared by every
   peer's saves and loads (`PEER_SAVE_LOAD_COOLDOWN_MS`, `net/xrr_net_manager.cpp`). It is one stamp
   because a save or load is host-wide, and only an accepted one stamps it
   (`stamp_peer_save_load_cooldown`; `tests/peer_save_load.lua`). Either refusal logs one line naming
   the requester's netid and answers it with `PEER_SCREEN_MSG` kind 3 (`XRR_SCREEN_SAVE_REFUSED`),
   which `OnPeerScreenMsg` shows as `st_xrr_save_refused_by_host`. The cooldown answers too: the message
   replaces the one before it on the HUD, so repeated presses do not stack †;
2. `OnPeerQuicksaveRequest` (`xrr_net_server.script`) refuses while the host is dead, then fires the
   host's own `on_before_save_input` under `XrrPlayerIdentityCall` of the requester's avatar, so a gate
   that reads `db.actor` (campfire mode's `bind_campfire.check_no_nearby_campfire`) judges the
   requester; with no avatar yet it fires unswapped. Only that callback is swapped: the dead-host check
   and the save itself stay the host's. `tests/peer_save_gate_identity.lua` saw the host's gate read
   the requester's avatar as `db.actor` and `AC_ID`, and the host's actor again afterwards; the
   no-avatar fallback and a real campfire-mode refusal are not run †. Either refusal logs (`PEER_QUICKSAVE_REQUEST refused: the host is
   dead`, `PEER_QUICKSAVE_REQUEST refused by host save gate`) and sends the requester the script
   event `xrr:save_refused`, shown as `st_xrr_save_refused_by_host` †. Otherwise it writes the next
   `quicksave_N` and returns true, which stamps the cooldown; a peer's save name is ignored.

After a save, `HOST_GAME_SAVED` shows the native "Game saved" message on every peer.

**A peer's load goes to the host or nowhere.** F9 is caught by the `on_before_load_input` handler in
`xrr_callbacks.script`, which vetoes and sends `SendPeerLoadLastSaveRequest()`. It is registered
`RegisterScriptCallbackPost` and sends nothing when another handler already vetoed; the menu's "Last save"
and an argument-less `load_last_save` (`CCC_LoadLastSave`) send the same `PEER_LOAD_LAST_SAVE_REQUEST`. A peer's
`load <name>` (`CCC_ALifeLoadFrom`) is refused ("Load blocked"). The peer asks the host's
`allow_peer_save_load` rule (read through `session_rule`) first: `xrr_menu.script` `on_main_menu_init`
greys out "Last save" while it is off, and the F9 handler still vetoes but sends nothing, logging
`peer load request not sent` (`tests/peer_save_load.lua`) †. The host (`handle_peer_load_last_save_request`,
`net/xrr_net_rpc.cpp`) runs `check_peer_save_load_allowed`, then refuses while another peer is in
flight (`xrr_level_any_peer_in_flight`) before it spends the cooldown or arms the menu block. Each
refusal logs one line naming the requester's netid and answers it with `PEER_SCREEN_MSG` kind 4
(`XRR_SCREEN_LOAD_REFUSED`), shown as `st_xrr_load_refused_by_host` †. Otherwise it stamps the
cooldown and runs `load_last_save`; the engine's own refusal of a load (`xrr_host_save_load_refused`)
stays behind it for the host's own loads.

**The peer's smart terrains keep only geometry.** `xrr_patch_client.script` replaces
`se_smart_terrain:update` on a peer with one that keeps `dist_to_actor` and
`smart_terrain.nearest_to_actor_smart`, which save gates such as YACS' `is_within_friendly_base` read,
and vanilla's `actor_on_interaction("smarts")` visit within 50 m, and drops respawn, registration and
`smart_terrain_on_update`.

**A peer's autosave is a transport artifact.** The engine writes one at each cross-level ChangeLevel,
and the next reload reads it. That is the one path where a peer save carries state, so every
peer-side spawn must be `flCanSave = FALSE`, or it comes back from that autosave and duplicates the
host's re-send ([saving](../engine/alife-objects-ids.md#saving)). No supported flow loads a peer save standalone, so do not design peer
state around one: "a peer save loaded in single player would misbehave" is no reason to change code.

**Per-player state lives in the host's PeerDb.** `XrrPeerDb` (`player/xrr_peer_db.*`) holds each
player's record: faction, money, position, vitals, inventory with ids, equipment, quickslots,
relations, PDA statistics, pstor and m_data keys. Engine-local actor state that has no PeerDb field
survives a cross-level reload, never a disconnect.

**PeerDb reaches disk only in the sidecar, at a host save.** `xrr_on_alife_save`
(`net/xrr_net_level_change.cpp`) snapshots every avatar's relations, stamps `last_seen` on connected
records, then `XrrPeerDb::save` writes `<save>.xrr_peers` (versioned; an older version loads and
migrates at the next save):
- only records with `has_character`, plus the host's car seat as a trailer;
- health floored at 0.01: a live 0 keeps a rejoin dead, but a saved 0 would make `load_last_save`
  restore a dead peer into a reload loop;
- with nothing to write, it deletes a same-name sidecar, so a stale one cannot resurrect another
  session's peers. A peer's ChangeLevel autosave runs the same path with an empty PeerDb, so it writes
  none.

**A new character is saved at once.** Without it, reloading a save from before the join would put
the player back on the faction screen. `fire_peer_new_character` (`net/xrr_rpc_join.cpp`), after
`xrr_on_peer_new_character`, arms a host save 5 s out, so that a mod's starter grants have reached PeerDb;
a later joiner in that window moves it back, and one save covers both. `xrr_join_autosave_tick`, a host
frame poll, then runs the console's `save <user> - autosave`, vanilla's new-game and transition slot,
while `XrrHostTransition::settled()`. The pending save is per-level state, so a transition or save load
drops it; a transition's own autosave writes the sidecar anyway. A console save runs no
`on_before_save_input` chain, so campfire, base or hardcore saving never refuses it, as it never refuses
vanilla's own autosaves; that bypass is intended. A dead host's save is refused by `CCC_ALifeSave` and
not retried. A returning player arms nothing. `tests/join_autosave.lua` saves, loads the autosave and
sees the peer detached as a known player; two joiners in one window are not run †.

**A host transition keeps the live PeerDb.** `XrrHostTransition::begin` arms `m_peerdb_keep_live`
(only with peers), and `xrr_level_on_alife_load` (`net/xrr_net_level_change.cpp`) then skips the
sidecar reload, so the flushes of departing peers that land after the autosave survive. A save load
disarms it and always reloads. A peer's leave closes with linger (`XrrLink::close_session`,
`net/xrr_link.cpp`), so its final flush is not discarded.

**Avatars never enter a save.** `CSE_ALifeCreatureActor::can_save()` defers to `flCanSave` instead of
vanilla's hard `true` (engine edit, `src/xrServerEntities/xrServer_Objects_ALife_Monsters.h`), so the
host's save holds no peer avatar; PeerDb is the player's record.

## Host-authored rules

### xrRazom's own settings

**xrRazom's options are engine console variables.** `core/xrr_settings.h` owns them, and
`core/xrr_console_commands.cpp` registers them. They persist in `user.ltx`, which `execUserScript` replays
before the device, the menu or the Lua VM exist. The Settings → xrRazom Co-op pages
(`modxml_xrr_options.script`) read them with `get_console_cmd` and write them with
`exec_console_cmd` + `cfg_save`. Rules:
- A bool option must be a mask command (`CCC_XrrMask` over `g_xrr_flags`). The options UI sends the
  literal `"on"` / `"off"`, and an integer command would `atoi` that to 0.
- Anything that persists is ordered against `execUserScript`, not against gameplay. A `cfg_save` before
  `user.ltx` loads writes every other console variable at its compiled default, and wipes the player's
  video, sound and control settings.

There are 21 of them: `xrr_player_name` (`CCC_XrrPlayerName`), 15 `CCC_XrrMask` bits and five `CCC_Integer`,
registered by `xrr_register_console_commands`, which the engine's `CCC_RegisterCommands` calls; defaults are the initialisers in `core/xrr_settings.cpp`. The
`XrrNetManager` constructor seeds the nickname from `xrr_player_name` and calls
`xrr_settings_apply_all()`, because a fresh install has no `user.ltx` line to replay.

**Each setting's owner decides its page.** The `xrrazom` page has one sub-page per class, the local
preferences split over two (`modxml_xrr_options.script` `build_page`):

| Class | Who decides | Peer UI | Where |
|---|---|---|---|
| Local preference | each player | editable | `xrr_player` (name, marks, names, players' HP, net health, tag duration) and `xrr_sound` (chat, chat sound, voice, microphone, voice volume, microphone volume, the microphone test) |
| Host-only | the host machine | — | `xrr_hosting` (host session, Steam, LAN port, max players) |
| Session rule | the host | locked, shown | `xrr_session` (friendly fire, rescue, rescue medkit, peer save/load, sync teleport, teleport radius, party fast travel, gather radius) |
| World-affecting mod setting | the host, by declaration | locked, shown | [the MCM overlay](#the-mcm-overlay) |
| Identity | the player, host-validated | editable | [`xrr_player_name`](#the-nickname-is-the-identity) |

`xrr_skip_mod_check` has no row: it is console only. `tag_duration` sits on the player page although it
travels in the message: it is the placer's own value.

**A session rule is read where it is evaluated.**
- Host-evaluated, so the peer's copy is never read: `xrr_allow_peer_save_load`
  (`check_peer_save_load_allowed`), `xrr_max_players` (the `HELLO` check and
  `xrr_gear_reserve_floor`, `sync/xrr_possession.cpp`), `xrr_skip_mod_check`, and `xrr_friendly_fire`.
  The host sits on every PvP path: `xrr_handle_peer_actor_hit_up` returns on the host's
  `!xrr_friendly_fire()`, and `xrr_relay_npc_hit_to_peer` runs on the host only
  (`net/xrr_rpc_npc_hit.cpp`).
- Carried per event, the initiator's value in the message: `xrr_tag_duration` (`sync/xrr_tag_sync.cpp`).
- Sync teleport is the host's: while the host's `xrr_sync_teleport` is off a peer's
  `PEER_TELEPORT_REQUEST` is echoed to the requester alone, which skipped its local move and whose
  overlay may lag (a console flip pushes nothing). Otherwise the host replaces the request's radius with its own
  `xrr_teleport_radius` before applying and broadcasting (`xrr_teleport_handle_request`). The peer's
  gates in `xrr_patch_teleport` and `xrr_patch_fasttravel` read the overlay (`tests/session_rules.lua`).
- Overlaid, so the locked page and every peer-side gate show the host's value: every row of the page. `xrr_travel_settings_authority.script`'s
  `SESSION_RULES` drives both `push_session_rules` and the Lua reader `session_rule(id)`; C++ reads
  `xrr_rescue` and `xrr_rescue_medkit` through `sync/xrr_wounded.cpp` `session_rule`.
  A peer reads the host's value from the overlay map at `options/xrrazom/xrr_session/<id>`, with its own
  cvar as the fallback.

**On a connected peer the session page is locked** (`lock_session_panel`, note
`ui_xrr_session_host_owned`). The four overlaid rows show the host's value through their `curr`
functors; `rescue_medkit` is enabled only while `rescue` is ticked (`install_medkit_row_dependency`,
reading the captured `_Check`). The peer's join screen persists show marks, names and players' HP
(`exec_console_cmd` + `cfg_save`, `xrr_ui_peer_faction.script`).

The keybind group `kb_grp_xrrazom` is injected into `ui\ui_keybinding.xml` (`inject_keybinds`); no whole-file copy ships.

### The MCM overlay

**The host authors the MCM values of the mods it declares.** The config fingerprint does not cover MCM
state, and with hundreds of mods any two machines can disagree invisibly. So:
1. **Host:** `xrr_mcm_authority.script` declares prefixes `"host"` or `"local"`, by longest prefix on
   whole path components (`declare("drx_da", "host")`, then `declare("drx_da/debug_mode", "local")`).
   An undeclared key stays local. The seed list is in that file (about twenty mod prefixes, each with
   its `"local"` exclusions); a mod patch adds its own with `xrr_mcm_authority.declare` or
   `_G.XrrMcmDeclare` (`xrr_patch_zcp.script` declares `SMR`).
   `collect` walks `ui_mcm.options` (built with `ui_mcm.init_opt_base()` when empty), so a never-opened
   key still gets its default; it skips `key_bind` and any option with `cmd`, pushes through
   `XrrMcm():AuthoritySet*`, removes keys no longer authored and flushes. It runs from `apply()` at
   every `on_game_start`, on the host in solo too, so the map is ready before anyone joins; then again
   per options Apply (`mcm_option_change`) and, debounced 250 ms on `actor_on_update`, after a late
   `declare`.
2. **Host → peer:** `MCM_AUTHORITY` (`sync/xrr_mcm_sync.*`, dispatched in `net/xrr_rpc_world.cpp`), a
   sub-action byte over full string paths and three value tags. The snapshot goes right after `HELLO`
   is accepted, even when empty; deltas and removes follow. It is a join-flow message, so the snapshot
   dispatches at the menu, before the join's Lua VM exists. A flush clears its pending sets even with
   no one to send to: a later joiner gets the snapshot.
3. **Peer:** the overlay map lives in C++ (`XrrMcmSync` statics). A snapshot replaces the map whole
   (a truncated one keeps the old map), a delta upserts, a remove erases.
   `modxml_xrr_mcm_authority.script` wraps the `axr_main.config` instance's `r_value` / `w_value` at
   dxml gather, above the per-instance read cache. While connected, a read of an authored key answers
   with the host's value and a write to one is dropped. Section `mcm` keys map as they are; section
   `options` keys map to `options/<key>`. So mods that read their settings at module load already see
   the host's values, and a locked MCM panel renders them for free.
4. **Peer, after a delta or remove:** `notify` calls `_G.OnMcmAuthorityDelta(csv)`
   (`xrr_net_client.script`) only with a level and `is_game_loaded()`, the join gate, because a delta
   can land mid-Phase-A. It sends `mcm_option_change` and `on_option_change`; it never runs functors,
   since an arrival is not an Apply. `XrrMcmSync::end_session` clears the map at `end_session` without firing change callbacks.

A key only one side has is harmless: one in the snapshot the peer's tree lacks sits inert, and a
peer-only key is local. On a peer, `dph_mcm_save_storage`'s save-load writes to authored keys die at
the write gate. C++ readers coerce across tags (`XrrMcm():OverlayTag/Bool/Number/String`).

**The `options/` channel carries vanilla options and xrRazom's overlaid session rules.**
`xrr_travel_settings_authority.script` pushes `ui_options` `gameplay/fast_travel/*` and
`gameplay/backpack_travel/*` as `options/<path>`, which a peer reads through the store wrap, and
`push_session_rules` pushes every session rule as `options/xrrazom/xrr_session/<id>` from the cvars,
which a peer reads through `session_rule(id)` (`ui_options.get` reaches an
appended page only because Modded Exes re-runs `init_opt_coder`, see [options-store.md](../engine/options-store.md#the-options-store)). The
host re-collects on every `on_option_change`, debounced 250 ms; C++ drops unchanged values. Its
`apply()` runs right after `xrr_mcm_authority.apply()` and locks the travel panels on a peer. So "never
authored" for `cmd` options holds for the MCM walk only: xrRazom's own cvar-backed rules are pushed
explicitly, and the peer never writes them to its cvar.

Traps:
- The overlay never calls `exec_console_cmd`. `cfg_save` runs on every options Apply and at clean exit,
  so a written value would persist into the peer's own `user.ltx`.
- Deltas go out to Connected peers (`MCM_AUTHORITY`'s row reach is `CONNECTED`): the ready filter would
  drop exactly the mid-join peer they are for.
- A momentary trigger must be `"local"` ([Decisions](#decisions-that-stand)).
- The host's setters compare before marking dirty. `on_game_start` re-collects the whole authored set
  on every level load, and the compare keeps unchanged values off the wire.

### The read-only lock

**A peer sees host-owned panels with the host's values, locked.** `xrr_ui_option_lock.script` wraps
`Reset_opt` for both `ui_options.UIOptions` and `ui_mcm.UI_MCM`:
1. it injects a notice entry at the top of the panel;
2. it strips the panel's presets for that render, since a preset click fills `opt_temp` for the whole
   panel;
3. it disables the panel's sliders (`_Track`) and the checkboxes it captured. A disabled control never
   fills `opt_temp`, so it cannot change on Apply or Default.

Neither `UIOptions` nor `UI_MCM` keeps a handle on a checkbox, so `capture_checks` (installed on both)
stores each one from the `Register` call `Register_Check` makes. Other control kinds are not
disabled (see [Known gaps](#known-gaps)).

The MCM panel locks when any of its options is authored (`xrr_mcm_authority`'s `should_lock`, note
`ui_xrr_mcm_host_owned`), so a mixed panel greys its local keys too; their values stay the peer's.
Several installs chain on `UIOptions` (session page, difficulty, travel); chaining is safe only while
the panels they claim are disjoint.

### Difficulty

**Gameplay and economy difficulty are session rules.** `xrr_patch_difficulty.script`:
- the host re-pushes its factors on any change (debounced to one send), and `JOIN_DIFFICULTY` carries
  them in Phase B;
- on a peer the setters drop local writes, and `OnJoinDifficulty` (`xrr_net_client.script`) applies the
  host's values through `set_game_factor_from_host` / `set_eco_factor_from_host`, the bypass;
- the peer's difficulty panels use the lock above.

Every options-menu edit goes through `game_difficulties`' two setters, except the trader-condition
slider, which is why the patch also marks dirty in `on_option_change`. `ui_mm_faction_select` writes
`state.diff_game` / `diff_eco` directly, so a new game's own init bypasses the gate.

### The world clock

**The world clock is host-owned.** On a peer, `xrr_time_advance_blocked` (`net/xrr_time_authority.cpp`)
refuses every local `change_game_time`. An action that legitimately costs time arms the next jump first
(`XrrWorld():ArmTimeForward`): the blocked jump is then forwarded to the host as
`TIME_ADVANCE_REQUEST`, and the host's `TIME_SYNC` brings it back to everyone. Fast travel works this
way (`xrr_patch_fasttravel.script`): a group action that needs a gathered party, with the time cost
charged once, on the host. The clock rules underneath are in
[the world clock](../engine/networking.md#the-world-clock).

## Actor pstor and m_data

The actor's pstor (`save_var(db.actor, …)`) and m_data are two script-storage channels. Each key is
either the host's or the player's.

Both directions ride `PEER_PSTOR` (`jf=1`), by sub-action (`XrrPeerPstorSub`, `sync/xrr_peer_pstor.h`):
`DELTA` (0x00) and `MDATA` (0x02) peer → host, `RESTORE` (0x01) and `SNAPSHOT_END` (0x04) host → peer;
0x03 is unused. C++ applies them; there is
no Lua handler.

### The host's pstor keys

**Host → peer is an allowlist** (`is_essential`, `sync/xrr_pstor_essentials.cpp`). The host's value
replicates only for:
- task-id keys and their `_fetch` / `_fetch_count` derivatives (`TASK_KEY_SUFFIXES`), which merge field
  by field instead of overwriting;
- keys ending in `_target_id`;
- six story literals (`ESSENTIAL_LITERALS`): `task_target_anomaly`, `task_target_anomaly_level`,
  `task_target_anomaly_analyzed`, `warfare_escort_task_smart`, `base_defense_level`,
  `zat_b30_days_cnt`;
- the `drx_sl_*` (storyline cursor) and `drx_df_*_relations` (faction matrix) families
  (`ESSENTIAL_FAMILIES`). Both are base Anomaly and compiled in. `drx_sl_task_giver_<npc_id>` carries
  an id in its key, which is safe: it names a host NPC in the shared id space.

The allowlist must answer the same on both machines. Its one input is the task database,
`misc\task\task_manager.ltx` and its `#include`d `tm_*.ltx`, loaded once into a private `CInifile`
(`ensure_ready`); its crc is the `HELLO` task-ltx check. A missing file logs
`classifier ready: task ltx MISSING`, and no key is then a task key.

**The host's keys arrive at join, and task keys again with each task update.** `XrrJoinSync::actor_pstor`
(`sync/xrr_join_sync.cpp`) sends the essentials, minus peer-local task keys, in the actor snapshot. Set
`xrr_pstor_dump_dropped 1` to log the names the filter dropped: the first check when a quest breaks on a
peer. Mid-session, `TASK_UPDATE` carries a task's whole family from the host's live pstor
(`write_task_pstor_family`, `net/xrr_rpc_pda.cpp`), applied before `OnPlayerTask`. That is the only
mid-session host → peer pstor path; other essentials reach a peer at join only.

**One function applies a host value** (`xrr_pstor_apply_host_value`, `sync/xrr_peer_pstor.cpp`), from
the snapshot and from the task rider. Under a task-id key a table merges: host fields overwrite,
peer-only fields survive, and a field the previous host delivery had but this one lacks is removed (the
peer keeps the last delivery per key, `host_baseline`). Scalars replace.

### The peer's own pstor

**Every other pstor key is the player's.** A peer's own values stand. Every 5 s the peer diffs every
capturable key of `xrr_get_actor_pstor()` against what it last sent and reports changes and deletions
as `DELTA` (`collect_capturable`, `report`):
- every non-essential key, whole; function, userdata and thread values are skipped;
- of a task-id table, only the peer's own fields (those absent from `host_baseline`);
- not a task key whose task is gone from `task_manager`'s `task_info`, so the next diff deletes it on the
  host.

It also flushes at session end (`XrrNetManager::send_final_peer_reports`) and at every dispatched
`LOAD_LEVEL`, which then disarms it. Caps: key 64 B, value 4 KB, 256 keys, bucket 64 KB
(`XRR_PEER_PSTOR_CAPS`, `sync/xrr_peer_pstor.h`). Host store, peer capture and the m_data sweep all
admit through `xrr_pstor_admit`, in wire order: `report` emits deletes first, then the baseline's own
keys (a refused update keeps its previous bytes, never a delete), then new keys in sorted order. The
peer's baseline is therefore what the host holds, whatever order `lua_next` walks the table in
(`tests/pstor_caps.lua`). The entries of each sent chunk are committed to the baseline
(`xrr_pstor_commit_sent`), so the baseline is what the host was sent. After a failed chunk nothing
more goes, since the host admits entries in wire order against its caps and only a sent prefix
admits there as it did in the peer's simulation; the rest is retried by the next report, whose line
ends `— send failed, <d> of <n> entries sent, the rest retried` †. `tests/pstor_partial_report.lua`
is its gate (not run †).

**The restore re-arms the reporter.** The host stores the bucket in PeerDb and sends it as `RESTORE` in
the actor snapshot, always ending with a count-0 terminator, even for an empty bucket. The whole
group is held until the actor's first update, so the restore always meets a live `db.actor`. The
reporter stays disarmed until that terminator lands, and only keys that applied enter its baseline:
an unapplied one would diff as a delete and erase the host's copy. Each key that does not apply is
logged (`restore: '<key>' not applied`), and a malformed entry is skipped, not the rest of its chunk
(`handle_restore`) †. Over a peer's own task key the restore adds only the fields the host's value
lacks (`apply_own_overlay`). On a cross-level ChangeLevel the peer keeps its live pstor and the
restore only seeds the baseline (`keeps_own_world()`).

**No report runs before the join completes** (`reports_open`, gating `xrr_peer_pstor_tick` and
`xrr_peer_pstor_flush`) †, except on a ChangeLevel boot. The capture classifies task keys against
`task_info`, which only the task bulk fills on a fresh boot, and the bulk lands after the first
update whenever the host holds the `CLIENT_READY` (after a host save load, until the m_data prime).
A report in that window would delete the peer's own task keys on the host and drop its record of
the host's task fields, so the next one would send those as the peer's own. `JOIN_PRE_COMPLETE`
follows the bulk, so `is_join_complete()` is the gate. A held report moves no baseline; the first
one after the join diffs against the restored baseline. A flush that comes before the join, or after
a `SESSION_RESET`, is skipped.

### The peer's m_data

**m_data keys are the player's only if the manifest lists them.** `xrr_peer_mdata.script`'s `manifest`
names the top-level keys that belong to the peer. A mod's patch adds one at `on_game_start` with
`xrr_peer_mdata.register(key, subs)`; with a sub-key list the key travels as only those subs and the
apply merges them into the live table, so the half the peer rebuilds locally survives
(`xrr_patch_experience_framework.script`). The engine reads manifest and sub-filter in one call when
the channel arms, so they cannot drift within a session. How to add a key:
[modding_guide.md §5.2](modding_guide.md#52-mod-data-in-m_data-add-it-to-the-manifest).

A key not in the manifest is lost at every fresh boot (join, same-level rebuild, save load); a
cross-level ChangeLevel keeps it, from the peer's own autosave. Never list a key that another channel
replicates: one value on two channels has two writers. Example: `sleep` and `drink` rode both the
manifest and `PEER_CONDITION`, and a crash-rejoin restored the staler copy; they are now
`PEER_CONDITION` only.

**Peer → host: a sweep every 5 s.** `xrr_peer_mdata_tick` (`sync/xrr_peer_mdata.cpp`, from
`XrrNetManager::run_peer_frame_polls`) reads `alife_storage_manager.get_state()` once, encodes every
manifest key straight off the live table into a scratch writer and byte-compares it with the cache of
what the host holds. It sends only changes and deletes as `MDATA` per-key deltas (`len 0` = delete).
It never fires `save_state`. Changes stage on a copy of the cache, and each sent chunk's entries are
committed from it (`xrr_pstor_commit_sent`); after a failed chunk nothing more goes, so the next sweep
re-sends only what the host was not sent †. Per key:
- `nil` → delete;
- a sub-filtered key with none of its subs present → skipped, cache untouched: a mod that has not
  filled its half yet must not erase the host's copy;
- a cached key the manifest no longer names → deleted, so the host converges on the manifest. A sweep
  with an empty manifest is refused with an error line, since it would delete every key.

Caps are admitted before the cache commits, through `xrr_pstor_admit` with `XRR_PEER_MDATA_CAPS`:
value 32 KB, plus the pstor bucket's count, total and key caps; deletes go first. An over-cap key is
logged once and keeps its old cache bytes, so the host keeps its last good copy. The chunker never splits an entry, so a big key travels as one large
reliable message.

**Values are encoded in C++.** `pstor_write_mdata_value` (`sync/xrr_pstor_serialize.cpp`) is
`pstor_write_value` plus one case: a userdata whose luabind class name is `CTime` is written as
`{ __xrr_ctime = utils_data.CTime_to_table(ct) }`; any other userdata is skipped. Lua keeps only the
decoder (`_G.xrr_mdata_decode`, which the item and world m_data channels use too). Values encode at
depth 7; the Lua decoder's 8 counts the enclosing table. A new channel that carries nested Lua tables
reuses `pstor_write_value` / `pstor_read_value` rather than a new encoder.

**Host: stored per key, never read.** `xrr_peer_mdata_handle` stores through the reader the pstor
bucket uses (`xrr_pstor_store_delta_entries`) into `PeerPlayerData::mdata`, and stamps `mdata_at`
with the host's game time when an a-life is up. The sidecar writes the map per key, then `mdata_at`.

**Host → peer: one blob in `WORLD_CREATE`.** `xrr_level_send_world_create` always writes `u32 len`, the
blob assembled from the map (`xrr_peer_mdata_assemble`) and `u64 mdata_at`, ahead of the gear block.
An empty map is `len 0`; a cross-level transition passes no record, so it is always 0 B. A length over
`XRR_PEER_MDATA_BLOB_MAX` marks the reader bad and skips the gear bundle behind it
(`handle_world_create`).

**Peer: apply at world create, arm at world ready.**
1. `XrrPendingRestore::apply_mdata` (`player/xrr_pending_restore.cpp`) → `xrr_peer_mdata_apply`
   overlays the manifest keys onto the live m_data and fires `load_state`, with no `save_state` first
   (no actor exists yet). It seeds the sweep's cache from the delivered blob, not from a re-encode, so
   the first sweep deletes a key a mod nil'd while the channel was down. On a cross-level move
   (`keeps_own_world()`) the empty blob leaves the cache as the level change's flush left it, the
   host's live record. An empty blob still counts as
   applied; a failed apply never arms, so the host keeps its copy.
2. At world ready (`XrrNetManager::tick_peer_world_entry`: game live, no world sync pending)
   `xrr_peer_mdata_fire_if_ready` fires the `save_state` prime once and arms the sweep.
3. At every `LOAD_LEVEL` and at session end, `xrr_peer_mdata_send` fires the prime, then sweeps; the
   level change then disarms; only session end clears the cache. A boundary with no live world
   (`xrr_world_ready`) is skipped: `save_state` bodies such as Anti Lag's read `level.name()`, an AV
   with no level. A skipped session-end boundary is an error line.

**Which keys are exact.** A mod that keeps its live table in m_data and mutates it (alias class, e.g.
`haru_skills`' `skills_levels`) is exact to 5 s plus the round trip; the world-ready prime is what
makes the alias. A mod that builds the value inside `save_state` (copy class: Experience Framework's
`traits_savedata`, `item_radio`'s `RF_freq`) is fresh only at boundaries. The remedy is a per-mod
patch that aliases the live source, not the mechanism. At a host save the sidecar is at most that
stale. `gameplay_disguise`'s `disguise_state` is not in the manifest: the host's `DISGUISE_RESTORE`
owns the disguise, and a stale copy-class `true` would survive a restore that says "not disguised".

**The `xrr_local_` prefix does nothing for the actor pstor.** A host key outside the allowlist never
goes down, whatever its name, and a peer's own `xrr_local_` key goes into PeerDb like any other (the
capture in `sync/xrr_peer_pstor.cpp` has no prefix filter). The prefix only filters the NPC pstor
snapshot that rides `NPC_LOCK_RESULT` (`pstor_strip_key`, `sync/xrr_pstor_serialize.cpp`).

**Trap: a mod baseline outside the manifest fabricates a delta.** A mod that keeps a `last_seen_X`
baseline in m_data, while xrRazom restores X through its own channel, sees X jump from 0 on every join.
Example: community goodwill restored through `RELATION_SYNC` against a 0 `tb_relations` baseline reads
as +250, "reputation earned", and spawns a reward package. `tb_relations` is deliberately not in the
manifest; do not "fix" it by persisting it.

Which GAMMA mods keep per-player state, and how each key fares on a peer under this model:
[PEER_PERSISTENCE.md](../gamma/PEER_PERSISTENCE.md).

## C++ and Lua

What C++ may call depends on which Lua VM exists. The export rule (a C++-called function must be
`_G.<name>`) is in [lua-script-env.md](../engine/lua-script-env.md#modules-namespaces-and-globals).

| Phase | Lua VM | How C++ reaches Lua |
|---|---|---|
| Main menu | the menu VM; `xrr_net_client.script` may not be loaded | Mostly not at all: `xrr_menu.script`'s `Update` polls `IsConnecting`, `PendingError`, `ConsumePendingAutoRejoin`. Two exceptions walk `xrr_menu.INSTANCE` directly: `SHOW_START` calls its `ShowFactionUI` (`try_show_faction_ui`), and a pre-game `LOAD_LEVEL` calls its `StartGame` (`try_start_game`) |
| Loading screen | none yet, then the join's new VM | Not at all. The cut await is pure C++; the boot hold's handlers keep state in C++ and gate any Lua call on `is_game_loaded()` |
| In game | the game VM | `xrr_lua_call_safe(L, "OnFoo", n)` on a `_G` export of `xrr_net_client.script` (peer) or `xrr_net_server.script` (host) |

**State that must survive the VM restart lives in C++.** The join destination is `pending_join()` on
`XrrNetManager`, not a Lua global; the MCM overlay map and PeerDb are C++ too.

**A DLL → Lua → DLL round trip is a loop.** If a Lua handler's only work is to call back into C++, the
logic belongs in C++.

## Cross-module invariants

Each of these is easy to break from a module that does not own it:
- **One ordered reliable stream.** Join order, the cut before `WORLD_CREATE`, and the snapshot
  precedence all rely on send order being apply order
  ([world_sync_overview.md](world_sync_overview.md#rules-every-path-follows)).
- **Join-flow or wait.** A message without `jf=1` in `net/xrr_msg_table.h` waits silently until the
  world is live ([networking.md](../engine/networking.md#the-inbound-queue-and-the-dispatch-pumps)).
- **Actor state rides the snapshot, never the join bulk.** The bulk follows `CLIENT_READY`, too late
  for the peer's first update.
- **The dispatch gate is the live world, `XrrNetManager::is_game_loaded()`.** C++ owns it: every
  local actor `net_Spawn` arms it, the first scheduler pass after that raises it (the binder's first
  update runs inside that pass, so the gate opens behind it), and `leave_live_world`, its only
  lowering, takes it down: at every teardown from `XrrNetManager::end_objects`, and earlier where a
  teardown is accepted but still queued (the host's level change, `LOAD_LEVEL`'s rejoin and ChangeLevel,
  `SESSION_RESET`) and at a session end †. The held actor-state group replays just ahead of that
  pass. Lua only reads it (`XrrNet():IsGameLoaded()`), so a `-keep_lua` VM changes nothing.
- **Info-portion deltas relay any to any.** Engine hooks in `inventory_owner_info.cpp` send them; the
  host re-relays to everyone but the originator (`xrr_send_any`; the rows' reach is `CONNECTED`), joining
  peers included. A remote
  one applies inside
  `InfoPortionApplyScope` (`net/xrr_rpc_join.cpp`), so it does not echo. Names that
  `xrr::infofilter::is_local` matches (fed by `BlockInfoPortion`) never leave the machine.
- **Host ids, always.** No id translation exists anywhere; a refused claim leaves an object absent.
- **Never end the session from a handler;** request it
  ([networking.md](../engine/networking.md#the-inbound-queue-and-the-dispatch-pumps)).

## Log lines that prove it

Every line contains `[xrRazom]`; warnings start `![xrRazom]` or `! [xrRazom]`. `…` stands for fields
left out.

| Line | Machine | Proves |
|---|---|---|
| `menu: 12 methods installed on ui_main_menu.main_menu` / `menu: injected btn_multiplayer into …` | both | The menu patch is in (the install line once per Lua VM) |
| `config fingerprint: … (N files in manifest)` | both, at startup | Compare the file counts of two installs |
| `join trial (<route>): handshaking from inside the world (…)` | joiner | A join from a loaded world opened a trial link; nothing in the world changed † |
| `join trial: the host accepted — leaving this world` / `join trial: at the main menu — the trial link is now the session's` | joiner | The acceptance (the first `MCM_AUTHORITY`), and the hand-off to the session at the menu † |
| `join trial: message type N ahead of the acceptance dropped` | joiner | An unreliable message overtook the `MCM_AUTHORITY`; harmless † |
| `join trial failed (<reason>): the world is kept` / `…: after the host accepted, the world already left` | joiner | The trial ended on a close, a failed connect or the 60 s limit † |
| `join trial cancelled: the world it was asked from is unloading` / `join trial cancelled: superseded by …` | joiner | The world unloaded before an answer (a save load, a level change, the menu), or the player asked for another join † |
| `<route> refused: the world is still loading — no link opened` | joiner | A join on a load screen or in a peer boot not yet live |
| `HELLO accepted: peer_id=… nick=…` / `HELLO rejected: …` | host | The handshake verdict and which check failed |
| `HELLO held: conn=… — <reason>` / `HELLO released: conn=… — …` | host | A joiner waited for a live world nothing was replacing, and when it was answered or dropped † |
| `[net] peer <netid>: <TYPE> refused, send buffer full — closing the connection` | host | A peer's send buffer filled; it was closed once with `ui_xrr_connection_lost` † |
| `[net] peer <own netid>: <TYPE> to host refused, send buffer full — ending the session` | peer | The peer's own send buffer filled; it left the session †. The host logs `end_reason=1000 end_dbg='send buffer full'` when the lingering close lands, then `Peer disconnected: netid=…` |
| `session lost — running end_session on main thread (reason: ui_xrr_connection_lost)` | peer | The session ended on a full send buffer, either side's †; a close from the host is preceded by `Disconnected from host: ui_xrr_connection_lost` |
| `cfg-diff: DIFFERS …` / `cfg-diff vs <side>: N differ, …` | both | The files behind a config mismatch, and the summary |
| `mcm authority: collected N keys (M skipped key_bind/cmd)` | host | The authored set at each level load |
| `mcm authority: snapshot N keys → peer …` | host | The overlay went out before `OnPlayerConnected` |
| `mcm overlay: <key> → host` / `mcm overlay: write to host-owned <key> dropped` | peer | A read answered by the host (once per key per VM) / a write gated |
| `mcm overlay: cleared (session end), N keys` | peer | The overlay is gone with the session |
| `PEER_CHARACTER_SELECT: nick=… faction=… money=… items=N -> LOAD_LEVEL` | host | A new character was built |
| `Sent WORLD_CREATE + actor snapshot to peer …` | host | The stream's tail left; when a bundle rode it, the next line lists the equipment |
| `LOAD_LEVEL \| target=… kind=…` | peer | The move arrived, and its kind |
| `LOAD_LEVEL \| same-level reload — disconnect + fresh rejoin` (or `save load (cross-level)`) | peer | The fresh-rejoin branch ran |
| `LOAD_LEVEL \| cross-level transition — load-screen hold armed` | peer | The ChangeLevel branch ran |
| `LOAD_LEVEL \| ChangeLevel not issued — transition gates rolled back` | peer | A refused ChangeLevel |
| `deferring LOAD_LEVEL (boot in flight)` / `replaying deferred LOAD_LEVEL #i of n held … superseded entries dropped` | peer | A move arrived mid-boot, and which one ran |
| `await cut: a newer LOAD_LEVEL is … — load aborted, returning to the main menu` | peer | A superseded boot gave way |
| `SyncJoinActorPstor: N essentials (M dropped by ownership filter) …` | host | The host's pstor keys in the snapshot |
| `[PeerMData] load: applied N keys (B), stored S s of game time ago` | peer | The m_data blob applied at world create |
| `actor-state hold: replayed N before first update` | peer | The held actor state ran, ahead of the world's first scheduler pass |
| `set_game_loaded(true)  was=false  queue=… is_host=…` | both | The world went live, behind that pass; once per world |
| `[PeerMData] sweep armed: N manifest keys, M host-held` | peer | The m_data sweep runs |
| `[PeerMData] sweep(<reason>): N keys, M deleted (B): <names>` | peer | A boundary sweep, with the keys it sent |
| `![xrRazom][PeerMData] sweep(<reason>): N keys, M deleted (B) — send failed, <d> of <n> entries sent, the rest retried: <names>` | peer | A sweep whose send failed after `d` of its `n` entries; the next one re-sends the rest †. `[PeerPstor] report(…)` ends `— send failed, <d> of <n> entries sent, the rest retried` the same way |
| `![xrRazom][PeerMData] save skipped (session end): not armed` | peer | The final m_data report was lost |
| `[PeerPstor] task '…' merged: N host fields, M own kept` | peer | A task key merged rather than overwritten |
| `hold shroud ON — input locked, god RT set, sound muted` / `hold shroud OFF (<reason>)` | peer | The load-screen hold's shroud, and what released it |
| `PEER_LEVEL_REQUEST suppressed — load-screen hold active` | peer | A changer touch dropped during the hold |
| `CLIENT_READY from '…' on level '…' but host is on '…' — redirect #N` / `— NOT redirecting …` | host | A wrong-level landing redirected, or not |
| `actor spawned on fake_start with pending join to '…' — override failed, sending CLIENT_READY for redirect` | peer | The relocation failed; the redirect will heal it |
| `on_host_save_load: detach LOAD_LEVEL sent to '…'` / `SESSION_RESET (no data) sent to '…'` | host | How each peer was treated at a host load |
| `transition blocked` / `save load blocked` / `PEER_LEVEL_REQUEST: transition blocked — waiting for '…' to finish loading` | host | The loading-peer barrier held, and which gate |
| `HOST: peer … is live` / `PEER_LIVE from peer … held behind its CLIENT_READY` / `PEER_LIVE from peer … dropped — not ready in this world` | host | The peer left the barrier's count (transitions and save loads no longer wait on it), waits behind its held ready, or reported a world it is not ready in |
| `PEER_QUICKSAVE_REQUEST refused by host save gate` | host | The host's own save chain vetoed a peer's save |
| `[possess] gear ids re-taken at disconnect` / `after load` | host | Gear ids stayed reserved |
| `[idspace] lease grant: id N already taken locally — dropped` | peer | A lease id collided; about the lease |
| `[idspace] gear restore: id=… sec=… taken locally — minting identity-less` | peer | The one caller still allowed to mint without the host's id |

The last two lines are easy to confuse; check which one a count counts.

An empty `armor=` in the host's equipment capture is not a strip bug when the player keeps the armour
in the ruck: `Take` auto-slots an item, and the restore's un-slot step undoes that on purpose.

## Decisions that stand

**Connect and identity**
- **The config manifest hashes the bytes each file had when it was opened, not the DLTX winners.** A
  winner CRC is the residue a file still owns: `DIFFERS` named identical bystanders, and `!key`
  deletes and files that win no key were invisible. Byte CRCs cover deletes, includes and empty
  sections, and match what 7-Zip shows. No remote size or path rides the wire: each side's log line
  carries its own.
- **A comment- or whitespace-only edit that reads as `DIFFERS` is accepted.** It can only show beside a
  real difference, since the diff prints only when the merged fingerprint already differs. Line
  endings, the one class that can hit every file at once, are kept out of the hash.
- **The nickname is the identity key, not a label.** Keying PeerDb by netid was rejected: a sidecar
  format change, and a LAN netid belongs to an install, not a player. So a mid-session change goes only
  through the host-validated rename (a raw one would orphan the record at the next `HELLO`), a rename
  may not take an offline record that `HELLO` would reuse, and old saves are not rewritten.

**Main menu**
- **Never ship a whole-file copy of a vanilla- or mod-shipped file; patch through a seam** (dxml
  injection, script callback, class assignment). xrRazom is the top MO2 priority, so a copy always
  discards another mod's: GAMMA UI's menu skin, MCM's own fixes.
- **The menu's network pump is C++** (`CMainMenu::OnFrame` → `xrr_menu_tick`), not a Lua `Update` wrap:
  a Lua wrap stops whenever a sub-dialog hides the menu. The polls stay in Lua because they drive
  Lua-owned message boxes.
- **A join from a loaded world is a trial, never a join in place,** and never a disconnect before the
  host has answered. Disconnecting first would discard the world on a failed join, and a world joined
  in place becomes half a peer world (saves and level changers forwarded to the host, and a
  cross-level `LOAD_LEVEL` that builds the peer's world from the solo autosave). The solo ESC menu's
  Connect therefore only starts a trial and returns to the world, after a confirmation, because an
  acceptance discards unsaved progress and ends the session this world is in. An autosave on the
  acceptance was the alternative, but a save during the hand-off is a riskier moment than a question
  before it.

**Join**
- **The peer never waits at the main menu, only on the loading screen.** A menu wait looks broken, and
  a slow GAMMA host save load takes long. A new wait for host data is a loading event that returns
  "not yet" while the pump keeps drawing.
- **A peer does not load the host's save.** It receives the host's registry as filtered rows
  ([world_sync_overview.md](world_sync_overview.md#the-model)) and its own state from PeerDb. A shipped
  save would carry the host's actor and inventory, the host's pstor and every player's m_data, and every
  squad, all to be stripped on arrival, and per-player Lua data would arrive opt-out instead of through
  the allowlist and the manifest.
- **Actor state rides the world-create stream, not Phase A.** Phase A follows `CLIENT_READY`, sent from
  the actor's `net_Spawn`, so it loses the race to the first update by a round trip. Rejected: holding
  the first update until `JOIN_PRE_COMPLETE` (seconds on every entry), a second copy in Phase A (two
  sources of truth), the group ahead of `LOAD_LEVEL` (it applied into the world being discarded), and
  booting on the bundle instead of the DETACH (it serialises the two loads). The replay waits for the
  world's first scheduler pass because `give_info` needs `db.actor`.
- **No engine pause during the load-screen hold.** The release needs a running engine (the pump runs
  on a paused frame, but mirror spawns need live ones), and a running world hands the player a
  caught-up world at the prompt. The player is simply not an agent until then. Game time advancing
during the hold is no leak: the peer's clock is the host's. The shroud is derived
  from `behind_load_screen()` every tick, not a latch of its own, and mutes by master volume, since
  `pause_emitters` would let emitters started during the hold play.
- **A host move waits for a loading peer by refusal, with no queue, timeout or override.** A replay
  seconds later would run a world change the host may no longer want; repeating the action is the
  retry, and a state that never clears is a bug to fix. A peer on the faction screen does not block:
  that would hold the host hostage to a player browsing loadouts. Three redirects is the bound past
  which a loop is a bug report.

**Saves**
- **A peer's save is delegated in `CCC_ALifeSave`, after the whole Lua veto chain.**
  `axr_main.make_callback` calls every handler with no early-out on `flags.ret`, so a handler inside
  the chain cannot see its verdict and would overrule every save-gating mod; no Lua binding sends the
  request for the same reason. Both machines gate. "Every player must pass" was rejected: an N-way
  request with timeouts for a hole that barely exists. MCM-driven save gates stay per machine.
- **The peer's smart terrains keep actor-local geometry and drop only simulation.**
  `smart_terrain_on_update` and `actor_on_interaction("smarts")` stay unraised; they wake mod
  simulation and encyclopedia side effects.
- **Peer durability is world durability.** A sidecar fresher than its save would restore peer state
  from a future the world rolled back past, so it is written only at save creation. Not to be
  re-proposed without new evidence: a session seam at `CLevel::net_Stop` for exact exit fidelity, a
  sidecar rewrite at a transition or after `HOST_GAME_SAVED`. Alt-F4 fidelity is a non-goal.

**Host-authored rules**
- **All of xrRazom's settings are console variables in `user.ltx`;** none is in `axr_options.ltx`. A
  value lives where C++ reads it, and MCM stays optional. The old `[mcm] xrrazom/*` keys are not read.
- **A received value is never written to the peer's store,** `user.ltx` or `axr_options.ltx`. The peer
  reads the overlay with its own cvar as the fallback.
- **A page is an authority class and a lock boundary.** Pages are appended, never inserted, and
  xrRazom never re-runs `init_opt_coder`. A locked panel is greyed and explained, not hidden.
- **Classify a setting by where it is evaluated before giving it a wire push.** Host-evaluated and
  event-carried settings need at most the lock; only a per-machine read needs the overlay.
- **An undeclared MCM key stays local.** Locking a local preference by mistake is an active wrong; an
  undeclared divergent world key is the status quo and costs one `declare` line once triage finds it.
  Authoring the whole `[mcm]` section was rejected for its reach.
- **The overlay wraps the store instance, not `ui_mcm.get` / `set`.** `On_Accept` writes `w_value`
  directly, mods read `r_value`, and the read cache sits under them all; one instance wrap covers every
  reader and writer, works without MCM, and keeps host values out of the peer's store by construction.
  The peer needs no key list: the received map is its authored set.
- **The MCM snapshot goes at `HELLO` accept, into C++,** not in a Phase-A message: mods read their
  settings at module load, before Phase A.
- **A delta fires change callbacks, never functors.** A mod whose effect lives only in its functor keeps
  its local behaviour until it next reads. Locks are per panel.
- **A momentary MCM trigger must be `"local"`.** Authored, the mod's reset through `ui_mcm.set` dies at
  the peer's write gate and the trigger fires forever (`drx_da/delete_dynamic_anomalies`,
  `extra_level_transitions/delete_level_transitions`).
- **`key_bind` and `cmd`-backed MCM options are never authored:** they are per machine, and an overlay
  would split a `cmd` option from the cvar the engine reads.

**Actor pstor and m_data**
- **Host → peer pstor is an allowlist.** A too-tight allowlist breaks a quest visibly and one pattern
  fixes it; a denylist clobbers peer state silently, and over 577 mods it is unbounded. No Lua extension
  table: base-game sync must not depend on a deployed script or sit outside the handshake. A new case
  is one `ESSENTIAL_FAMILIES` line.
- **The pstor capture is a periodic C++ diff,** not a `save_var` wrap or a `__newindex` proxy: mods write
  `st.pstor[k]` directly, and LuaJIT 5.1 has no `__pairs`, so a proxy breaks every mod that iterates.
  Task keys merge, because the host re-rolls a task's params mid-task, and capture only the peer's own
  fields, or stale host fields would resurrect at rejoin. The peer's keys get their own PeerDb bucket,
  not a bigger `PEER_VAR`.
- **The m_data channel never fires `save_state` on a timer.** One registry fire measured 51–70 ms on an
  early GAMMA save (3–10 ms on vanilla); a mature save was never measured. So the sweep reads live
  tables, and `save_state` fires only at world ready, `LOAD_LEVEL` and session end, on the real m_data
  (some mods ignore the argument and read `get_state()`). Every key is swept every 5 s: a one-key
  rotation made staleness manifest × 5 s and lost a spent skill point at a save. No dirty tracking: LuaJIT
  has no write hook, and the encode walk is the fingerprint.
- **No `save_state` before the world-create `load_state`:** no actor exists, and `make_callback` does
  not `pcall`, so one raise aborts the chain. Accepted: a non-manifest mod whose `load_state` assigns
  straight through reads nil where it read its default. `on_before_load_state` / `on_after_load_state`
  are not fired: they are version migrations, and the latter re-creates a-life objects.
- **Never list a key in the manifest that another channel replicates live.** Nor a world or spawn table
  (`tb_*`, `slht_reward_table`, `disguise_previous_relation`), a key a consumer reads at first update
  before the apply (`bolts`, `npe`, `disguise_can_communicate`, `drx_da_opened_articles`), or an
  id-bearing key (`lastHelmetId`, `item_uses_data`, `carried_mags`). `bolt_slot` would loop bolt
  duplication.
- **m_data travels as per-key deltas in its own map.** Whole-blob sends cost the whole manifest per
  change; prefixing m_data keys into the pstor bucket was rejected because the two restore at different
  points under different caps. The store time rides beside the blob, never as a key in it, and an
  empty map is `len 0`. CTime is matched by luabind class name: bound classes share one metatable. Do
  not make the chunker split an entry; GNS reliable carries 512 KB.
- **The arena deposit bridge stays a special case.** The peer writes `PEER_VAR "arena_deposit"` (a csv
  of item ids) and the host keeps it in `xrr_local_arena_deposit` (`xrr_patch_common.script`). Folding
  it into the pstor channel is dropped.

## Known gaps

**Not built**
- **Character select is a first cut.** Items all go to the ruck (no armour or weapon auto-equip),
  condition is 1.0 where vanilla's new-game equipment rolls 75–85 %, and `profile_name` is not set.
- **Three new-game modes are off on a peer.** Azazel would take over a mirror's body. Ironman's lives
  and save-file edits are per save and per machine, with no co-op design yet. The timer is enforced
  only by the host's gate, so a peer sees no cooldown message.
- **The host's save gate judges only what the identity swap reaches.** Under the swap in
  `OnPeerQuicksaveRequest` a gate's `db.actor` position reads move to the requester; reads the swap
  does not cover stay the host's: GAMMA YACS's `smart.dist_to_actor` and
  `surge_manager.actor_in_cover()`, its `redeem_token` (spends from the host's pool), Car Fixes' `InCar`
  flag. A refusal's `actor_menu.set_msg` still shows on the host's screen. †
- **Lists, inputs and radios stay clickable on a locked panel** (MCM, difficulty, travel, session);
  sliders and checkboxes are disabled. A value holds where a gate sits behind the control: the
  difficulty setters, the overlay's write gate.
- **`load_last_save`'s own refusals on the host reach no peer.** `CCC_LoadLastSave` refuses with no
  last save, a missing file, a corrupt one or an invalid name, and logs only on the host. By then a
  peer's request has spent the cooldown and armed the 30 s menu block.
- **The host's `load_last_save` runs no load chain.** The peer's own load-gating mods do veto its F9.
- **A nickname rejected for a `%`, `"` or stray space reads "already in use"**: it reuses
  `ui_xrr_nickname_taken`, since a new string needs all three locales.
- **Two whole-file overrides still ship,** each replacing a GAMMA mod's copy: `ea_prefetcher.script` and
  `configs/text/{eng,rus,ukr}/st_items_money.xml` (a dxml edit would skip `ukr`).

**Accepted limits**
- **A refused scripted `change_level_now` is lost,** not replayed.
- **A task-ltx or world mismatch names no file;** those checks log two crcs.
- **Id-bearing m_data keys are excluded from the manifest, not remapped.**
- **Copy-class m_data keys lose a peer crash's changes** since the last boundary (`traits_savedata`,
  `last_ctime`, `RF_freq`).
- **A manifest mod whose `load_state` registers after `on_game_start`** has its default written back
  by the world-ready prime.
- **The host never prunes finished tasks' own fields before `RESTORE`;** they restore briefly and the
  peer's first diff deletes them.
- **A mod with its own `ini_file_ex("axr_options.ltx")` bypasses the overlay.**
- **A stalled host keeps a peer on the load image, shrouded:** the load-screen hold has no timeout.
  Its release restores input, `AF_GODMODE_RT` and volume unconditionally, over anything a third party
  set.
- **A save from before a rename restores the old-name record;** the renamed peer joins that world as a
  new character.
- **A peer that submits its character seconds before a host save load is kicked.** It has
  `has_character` set but is in no sidecar yet.
- **A redirected peer whose own `ChangeLevel` is refused holds the in-flight barrier until it
  leaves** †. The refusal in `handle_load_level` sends no new `CLIENT_READY` or `PEER_LIVE`, and the
  `PEER_LIVE` of the world it stays in was dropped behind the redirect. It needs a Lua error in
  `ChangeLevel`; the same holds for a peer whose forged `CLIENT_READY` `xrr_sent_by` refused. A peer
  the host is discarding after a save load also has every message dropped until it leaves, or until
  a `CLIENT_READY` ends the discard; one sent `SESSION_RESET` is no longer registered at all.

**Defects and risks**
- **A join refused on a load screen shows nothing.** `start_join_trial` refuses while the world is not
  live, but there is no actor to tip (`xrr_receive_game_news` returns without one), so only the log
  line records it.
- † **The join trial's acceptance is the point of no return.** Past it the world is gone; a join that
  then fails (the host quits during the boot, the link drops during the cut) ends at the main menu with
  the reason, and unsaved progress in the world that was left is lost. The ESC menu warns of it before
  the trial starts; a Steam overlay join does not.
- **A join from the ESC menu that starts nothing says "invalid address"** whatever the cause: a
  malformed address, but also a LAN join to the host this world is already in, or no transport.
- **`register_player_dummy` is not idempotent** on rejoin or respawn.
- † **A connect that starts during a long host load can time out.** The host accepts connections on its
  main thread, so a connect begun while the host is on a load screen can hit the transport's
  initial-connect timeout; the peer sees `Timed out attempting to connect`. A `HELLO` that arrives once
  the connection is up is held, not lost.
- † **The level-mismatch redirect re-mints the lease.** `handle_client_ready` (`net/xrr_rpc_join.cpp`,
  `CLIENT_READY … on '<level>' but host is on '<level>' — redirect`) sends a `TRANSITION` `LOAD_LEVEL`
  with no cut, whose `xrr_level_send_world_create` calls `xrr::idspace::host_mint_lease_inline`, which
  first frees the peer's lease (`host_free_lease`). After a world swap that is unsafe: the peer's
  cross-level transition keeps its old world, with entities at the freed ids. Inferred, not
  established, which paths still reach it after a swap: a `CLIENT_READY` from a `fake_start` landing,
  which `host_client_ready_passes_discard` lets through during a save load's `DETACH`, and a peer whose
  redirected or cross-level boot lands on another level than the host's.
- † **The host's own scripted `change_level` between a save load's commit and its teardown** would take
  the edge `SaveLoading → Transitioning`, which `XrrHostTransition::enter` does not allow: it asserts
  (`xrr_phase_log`, with `xrr_phase_assert` at its default 1), or with the switch off logs `illegal
  edge … taken`.
- **A pstor key the host holds but the peer failed to apply is missing from the peer's baseline** †,
  so the peer undercounts and the host can refuse a last key the peer recorded as sent. Only a data
  fault leaves one unapplied (an undecodable value, an own-field overlay over a non-table, a failing
  `save_var`), so the host keeps it and sends it again at every restore, where it is logged.
- **A peer's `sr_teleport` cross-level route may not be caught as a group level change.** Vanilla
  `ui_sr_teleport` moves the actor with `set_actor_position`, which does not reliably reach the
  `change_level` interception that sends `PEER_LEVEL_REQUEST`. Unverified: `xrr_patch_common` now
  sends a transition-pending notice at the Yes click for map-edge routes, which may cover it.
- **Bare `open_route(...)` calls inside `txr_routes` may bypass the route wrapper** (the guide-purchase
  `open_route_and_money_*` paths). External callers and the `opened_routes` flag are covered.
- **Immersive Travel (`ka_travel.script`) is not wrapped.** It teleports by dialog with a cross-level
  `ChangeLevel`, outside the fast-travel patch.
- **The writer that stomps a queued `NET_Packet`'s count was never found.** `NET_Event::import` drops
  such a packet and logs it ([networking.md](../engine/networking.md#containers-packets-and-init-traps));
  that line is the hook if it recurs.
