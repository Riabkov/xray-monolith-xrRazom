# xrr_test command reference

What a test's `host(t)` / `peer(t)` coroutine can call, read from the code on this
branch. **Role**: where the call works (H = host, P = peer). **Timing**: *sync* =
done when the call returns; *frame+* = lands on a later frame, so poll with
`t.wait_until`; *RPC* = one network hop. Paths are relative to the repo root.
Nothing marked UNCONFIRMED was verified; none of the recipes at the end has been run.

## 1. The harness lifecycle (read this first)

- **One run of a role function per world entry.** Every new ALife rebuilds the Lua
  VM (`restart_all`, `src/xrGame/alife_simulator.cpp:28`). That happens on the peer's
  join (`start server(...alife/new)`), on every level change on both sides, and on
  every save load. The coroutine, its locals, `failures` and the `timeout` deadline
  all die. The new world runs the role function again **from the top** and logs
  `READY` again. State that must outlive an entry goes in:
  - `level.name()`, for a level-change test;
  - the peer-var channel (§6), driven by the host. The host's VM survives a peer's
    disconnect, but not the host's own level change or load.
  - a file you write with `io.open`.
- **The runner reacts every time the main menu opens without a level loaded**
  (`modxml_xrr_test.script` `on_menu`). The Lua menu is rebuilt on each opening
  (`src/xrGame/GamePersistent.cpp:736`):
  - host: runs `start server(<save>/single/alife/load)` again, so a host dropped to
    the menu reloads the fixture;
  - peer: makes one `XrrNet():Connect(spec.connect or "127.0.0.1:27015")` attempt.
    If it fails, the error box stays up and there is no retry.

  The in-game ESC menu does nothing (`level.present()`).
- **The coroutine only runs from `actor_on_update`.** Nothing ticks at the menu or on
  load screens, and `t.wait` counts `time_global()`, which freezes while the game is
  paused. Use `t.wait_until` for one-frame events: a coroutine asleep in `t.wait`
  can miss the last frame before a disconnect.
- **The peer's runner waits `not XrrNet():JoinSettling()` before `READY`.** The host
  waits for `-xrr_peers` avatars after `READY`. The host test also only finishes
  once its peer count is 0 (`peer_grace`), so peers always quit first.

## 2. Session predicates

| Call | Role | Meaning / gotcha |
| --- | --- | --- |
| `XrrHosting` | H | Plain global: the listen socket is open, hosting with or without peers. False through `on_game_start` on the host's first world entry. |
| `XrrSessionActive` | both | Plain global: hosting, or a live link to a host. |
| `XrrPeerCount` | both | Plain global: other players' avatars registered here. |
| `XrrPeering` | P | Plain global (`XrrNetManager::is_peering`): in a session and not the host, or the loaded level's creatures are the host's. Stays true after `EndSession` or a lost link until `disconnect` unloads the world. |
| `XrrOwnsWorld` | both | Plain global, `not XrrPeering`: hosting or solo. |
| `XrrIsConnected()` | P | `XrrNet():IsConnected()`, meaning a link handle exists. True as soon as `Connect` returns, before the join; use `JoinSettling()` for "joined". False the moment the link goes, while `XrrPeering` stays true. |
| `XrrIsHosted()` / `XrrIsHost()` / `XrrIsClient()` | both | Deprecated aliases of `XrrHosting` / `XrrOwnsWorld` / `XrrPeering` (`xrr_core.script`): each logs one `[xrRazom] deprecated:` line per VM. A test asserts on the new names. |
| `XrrNet():JoinSettling()` | P | True while the load-screen hold or gear restore is pending. |
| `XrrNet():PendingError()` / `ClearPendingError()` | P | Why the session ended (host ended it, lost, kicked). It stays set until cleared, so clear it at the start of a test that waits for it. |
| `XrrNet():GetMySNETID()` | both | Own netid as a decimal string. |

## 3. Roster (`XrrPlayers()`) — 1-based

The index arithmetic is at `src/xrGame/xrRazom/net/xrr_net_script.cpp:296-303`.
Index 0 or anything past the count returns the "missing" value.

- **The store is an unordered set.** An index is only good within one pass; re-scan
  rather than cache `i`.
- **Host list:** guests' avatars, added as each spawns.
- **Peer list:** the host's avatar (`IsPeerHostAt(i)` true) plus the other peers,
  never itself.
- **Timing:** entries appear only when the avatar spawns. That is before the peer's
  own `READY`: a host saw `peers joined` about 5 s earlier.

| Call | Returns |
| --- | --- |
| `GetPeerCount()` | avatars registered. Drops on the host in the same update a peer leaves; host `EndSession` clears it at once. |
| `GetPeerLocalIdAt(i)` | object id (same on both machines). 0 when missing — 0 is also the actor. |
| `GetPeerNicknameAt(i)` | `""` if that avatar is offline. |
| `GetPeerNetidAt(i)` | decimal string, `""` when missing. |
| `IsPeerHostAt(i)` | true only on a peer, for the host's avatar. |
| `GetPeerHealthAt(i)`, `IsPeerWoundedAt(i)`, `GetPeerOutfitAt(i)`, `GetPeerFactionAt(i)` | per-avatar state. |
| `PeerAvatarId(netid)` | id or -1. |
| `PeerNickByNetid(netid)`, `PeerNickByConn(conn)` | H; `""` if unknown. |
| `IsPlayerDummy(id)` | true for an avatar id. |

## 4. Creating and releasing

| Call | Role | Timing | Gotchas |
| --- | --- | --- | --- |
| `alife():create(sec, pos, lvid, gvid [, parent])` | H | se sync; object frame+ | Parentless: online on a later switch pass. Parented to an online object: appears when the client handles M_SPAWN (antifreeze can delay it). Poll `level.object_by_id(id)`. |
| same, on the peer | P | — | **Create gate** (`xrr_client_alife_create_blocked`, `src/xrGame/xrRazom/sync/xrr_entity_release.cpp`): returns `nil` and logs `!XRR: alife():<sec> blocked on client`, except `parent == 0` (the local actor) or while `XrrNet():PeerChainWindow()` is open. |
| `alife():xrr_create_direct(...)` | P | se sync | Ungated. A parentless creature made this way counts as host-owned **by class**: `alife_release` refuses it, and so do a script's `obj:kill`, `se:kill` and `alife():kill_entity` on it; only a lethal hit kills it, and that sends `PEER_NPC_K`. Its id can collide with an incoming host id, which releases it. |
| `alife_create(sec, pos, lvid, gvid [, parent])` | H; P only with a parent | as above | Peer, no parent: returns `nil` silently (the `_G.alife_create` replacement in `xrr_patch_client.script` `apply`). |
| `alife_create_item(sec, db.actor)` | P | RPC | Goes through the host; returns an id or -1. Other owners: `nil`. |
| `level.spawn_item(sec, pos, lvid, parent)` | both | frame+ | No gate, returns nothing. On a peer it makes an entity the host never learns of — don't use it in tests. |
| `alife_release(se_or_obj)` / `alife_release_id(id)` | both | sync for se | Creatures leave through their squad. On a peer a host-owned entity is refused (`false`). |
| `alife():release(se, true)` | both | se sync; object frame+ | Same peer refusal (`[release] ... blocked on peer`). |
| `xrr_release_direct(id)` | both | se sync | Ungated, for peer-local entities such as task shadows. On a host-owned id it destroys only the local copy, and nothing reaches the host. |
| `XrrAlife():RequestEntityDespawn(id)` | P | RPC, no reply | Host side refuses stalkers, monsters and avatars. A no-op on the host. |

After a release `alife_object(id)` is nil at once; `level.object_by_id(id)` only after
the client's destroy pass. Possible bug: `alife_release_client` passes the se object,
not its id, to `RequestEntityDespawn` (`xrr_core.script:210`); runtime effect
UNCONFIRMED.

**Create gate controls:** the peer session arms it; nothing disarms it while the peer is
connected. `XrrNet():SetClientCreateGate(bool)` is a deprecated no-op that logs
`[xrRazom] deprecated: XrrNet():SetClientCreateGate() ...` once per process.
`XrrNet():SetPeerChainWindow(bool)` opens it and also forwards host-owned releases to the host.

**Id-claim hooks** (read from the code, not run). Console commands registered only when the command line holds
`-xrr_test ` or `-xrr_suite ` (`xrr_register_console_commands`), so `test.ps1` launches
have them and a normal launch does not. They act on the peer's claim of a host id
(`xrr_claim_host_id`, `src/xrGame/xrRazom/sync/xrr_mirror_map.cpp`) and log under
`[xrRazom][test]`; none returns a value, so a test reads its log line.

| Command | Role | Effect |
| --- | --- | --- |
| `t.cmd("xrr_test_claim_hold <section>")` / `<id>` | P | While set, every claim of that section, or of that one id, returns Wait. A site with a park holds the row: creation rows, an NPC's child rows (parked as creation rows), squad rows, ground and parented `ITEM_SPAWN`, `WORLD_OBJECT_SPAWN`, gifts. A grenade's copy waits 2 s and 60 frames, or until its section's `destroy_time` has passed in real time if that comes first, then is dropped. Hold only a section the test alone creates. A bare number is an id. One slot, replaced by each call and kept across world loads. Logs `claim hold on <arg>`. |
| `t.cmd("xrr_test_claim_hold off")` | P | Clears it; the parks retry on their next tick. Logs `claim hold off`. |
| `t.cmd("xrr_test_reserve_id <id>")` | P | Takes a free id in the generator with no entity behind it. Logs `id=<id> reserved`, or `reserve id=<id> refused` when the id is taken. |
| `t.cmd("xrr_test_free_id <id>")` | P | Gives it back. Refused (`free id=<id> refused`) for a free id, one an entity wears, or one in this peer's lease pool: an unchecked free corrupts the generator. |

- The hold is checked after the refusal of an id reserved with no entity and no
  lease, so a reserve refuses the parked row on the next tick even while the hold is
  on (`reserved here with no entity and no lease, refused`).
- Clear the hold and free a reserved id in `t.defer`.

## 5. Kills — `obj:kill(who)` is async on both sides

`kill` sets `AlreadyDie` and sends `GE_DIE`. `obj:alive()` flips only when the client
handles it, a frame or more later (`src/xrGame/Entity.cpp:263-311`). A second `kill`
before that logs "attempt to kill dead object".

- **Host kill:** `Die` sends `NPC_DIED` to joined peers; the mirror dies when the
  message is handled. An offline mirror just gets health 0.
- **Peer kill of a mirror or an avatar:** refused (read from the code, not run).
  `obj:kill(who)` on a host creature or another player's avatar, and `se:kill()` on a
  host creature's record, return without killing and log
  `![xrRazom][authority] obj:kill blocked on peer: id=<id> sec=<section>` (or
  `se:kill`); nothing reaches the host. A test kills from the host instead. The
  peer's own actor and its own task shadows still die by script.
- **A mirror's local death** (a crow the peer shot, or hit lethally from script:
  `obj(crow):hit(h)`, as `mirror_lifecycle` does): `PEER_NPC_KILLED` (log name
  `PEER_NPC_K`, counted only in `[xrRazom][RPC-out]` with `xrr_rpc_stats 1`) goes to
  the host, which calls `Die()` with the peer's avatar as the killer.
  - The host ignores it if the victim is offline there, already dead or
    invulnerable.
  - The peer's copy then stays dead locally; no correction path was found
    (UNCONFIRMED).
- **Poll:** `t.wait_until(function() local o = level.object_by_id(id) return o and not o:alive() end, ...)`.

## 6. Host <-> peer data channel (strings only)

| Call | Role | Effect |
| --- | --- | --- |
| `XrrPlayers():SetPeerVarOf(nick, key, val)` | H | Writes the peer's PeerDb entry and, if connected, pushes it to that peer (RPC). `false` if the nick has no record or when called on a peer. |
| `XrrPlayers():GetPeerVarOf(nick, key)` | H | Reads the PeerDb entry (`""` if unset). |
| `XrrPlayers():SetPeerVar(key, val)` | P | Stores locally and sends `PEER_VAR` to the host's PeerDb (RPC). |
| `XrrPlayers():SetPeerVar(key, val)` | H | Host-local scratch only; nobody sees it. |
| `XrrPlayers():GetPeerVar(key)` | both | Local store, `""` if unset. |

- **Limits:** key 1-64 bytes, value at most 4096 bytes, at most 32 keys per peer
  (enforced on the host only). An empty value deletes the key. Pass strings
  (`tostring(n)`).
- **Persistence:** stored in the save's `.xrr_peers` sidecar. The peer's local copy
  is cleared at session reset and refilled from the host when its avatar respawns.
  This makes it the channel for phase state across a peer's disconnect and
  reconnect, but clear the keys at the end so they don't leak into the next run.
- **One-shot events:** `xrr_script_event.register(name, fn)` and
  `xrr_script_event.send(name, target, args)`, where `target` is `""` (all others),
  `"host"` or a netid. Reliable, no reply; the handler gets `(args, sender)`.

## 7. Connect, disconnect, ending the session

| Action | Call | Role | What happens |
| --- | --- | --- | --- |
| Peer leaves | `XrrNet():EndSession(); t.cmd("disconnect")` | P | See below. |
| Peer joins | `XrrNet():Connect("127.0.0.1:27015")` | P, from the menu | The runner already does this on each menu opening. With a level loaded it starts a join trial instead: `IsConnected()` stays false and the world stays as it is until the host accepts (`tests/join_trial_keeps_world.lua`). |
| Host ends hosting | `XrrNet():EndSession()` | H | No console command does this; the host continues solo. |
| Host quits | `t.cmd("quit")` with a peer connected | H | Ends the session at the unload, so it sends `SESSION_RESET` †. |

**Peer leaves.**
- `EndSession` is sync: it sends the final reports and closes the link.
- `disconnect` is deferred: it unloads the level and ALife and opens the menu, and
  there the runner reconnects once.
- On the host the avatar is released, `OnPlayerDisconnected` fires and
  `GetPeerCount()` drops in the same update.
- A bare `disconnect` or `quit` ends the session too, at the unload
  (`tests/peer_bare_disconnect.lua`), so every peer log carries the
  `peer world unloading outside a co-op transition` line after `DONE`.
- Between `EndSession` and the unload, the leftover world is still a peer world:
  `XrrPeering` is true and `XrrSessionActive` / `XrrIsConnected()` are false.

**Peer joins.**
- The input must contain a `.`; `"localhost"` does nothing. `:27015` is added when
  no port is given.
- If the host knows the nick it sends LOAD_LEVEL and the peer boots a fresh world.
  Otherwise it opens the faction screen, and the test stalls.
- Reconnecting while the host still lists the old link is ignored, or refused as
  "nickname taken". Always `EndSession` first.

**HELLO hold hook** (read from the code, not run; registered only under the test switches,
like the id-claim hooks in §4).
`t.cmd("xrr_test_hold_hello 1")` (H) holds every incoming HELLO, its connection left open:
the transport logs `Host accepted incoming conn=<n>:`, the handshake `HELLO held: conn=<n> —
test hold`, and nobody is registered. `xrr_test_hold_hello 0` lifts it; a held HELLO is then
answered on the next net tick unless the host's world is being replaced (a transition, or a
save load past its gate), and logs `HELLO released: conn=<n> — the host's world is live`. A
held connection that closes logs `HELLO released: conn=<n> — dropped, ...`. The command
itself logs `[xrRazom][test] HELLO hold on` / `off`. A peer waiting on a held HELLO sits at the menu with
`XrrNet():IsConnected()` true, so the runner does not reconnect it. Set it back to 0 in
`t.defer`. `hello_during_load.lua` uses it.

**Forged-sender hook** (read from the code, not run; registered only under the test switches).
`t.cmd("xrr_test_forge_sender <TYPE> [netid]")` (P) sends the host one message of `<TYPE>` whose
payload names `netid` as its sender (default a bogus `16045690984833335023`), every other field
aimed at nothing. `<TYPE>` is one of `PLAYER_STATE`, `PLAYER_EQUIPPED`, `PLAYER_GRENADE_THROW`,
`PLAYER_DIED`, `PEER_ANIM`, `ACTOR_SHOTS`, `WPN_STATE_EDGE`, `PLAYER_TAG`, `PEER_NPC_KILLED`,
`DETECTOR_BEEP`, `CORPSE_DRAG`, `PEER_DESTROYABLE_HIT`, `PEER_HELI_HIT`, `PEER_CHARACTER_SELECT`,
`WOUNDED_ENTER`, `WOUNDED_EXIT`. The peer logs `[xrRazom][test] forged <TYPE> naming <netid> sent`;
the host logs `<name> refused: names <netid>, sent by <peer netid> (logged once per connection)`,
where `<name>` is `<TYPE>`, or `WOUNDED_STATE ENTER` / `EXIT` for the last two. The refusal logs
once per connection and name, so a second forgery of one type in a launch leaves no new line.
`forged_sender.lua` uses it.

**Corpse-grab hook** (registered only under the test switches).
`t.cmd("xrr_test_corpse_grab <corpse_id> <element>")` (P) sends the host a `CORPSE_DRAG` grab of that
corpse by that bone id, naming this peer's own netid; neither number is checked on the peer, and no
local drag state is set, so nothing releases it at the next Use. The peer logs `[xrRazom][test] corpse
grab sent: corpse <id> element <n>`. A bone past the model logs on the host `CORPSE_DRAG refused: element
<n> past the model's <m> bones (logged once per connection)`; a grab of a live, offline or unknown object, or
before the avatar has a physics character, is dropped with no line. `xrr_test_forge_sender CORPSE_DRAG
<own netid>` is the release. `corpse_drag_bone.lua` uses it.

**PEER_LIVE hook** (registered only under the test switches).
`t.cmd("xrr_test_send_peer_live")` (P) sends one `PEER_LIVE` now, whatever the peer's state, and leaves
the peer's own one per world entry as it was. The peer logs `[xrRazom][test] extra PEER_LIVE handed to
the link`; the host answers as to any other: `HOST: peer <netid> is live`, `HOST: PEER_LIVE from peer
<netid> dropped — not ready in this world`, or held behind a deferred `CLIENT_READY`.
`redirect_keeps_barrier.lua` sends it from inside the peer's handling of a redirect.

**Dispatch hold hook** (read from the code, not run; registered only under the test switches).
`t.cmd("xrr_test_hold_dispatch <frames>")` (P) stops the peer's non-join-flow dispatch
(`dispatch_pending`): every message that is not `jf=1` stays queued, while the join-flow pump
still runs, so a `LOAD_LEVEL` is still handled and its drop watermark judges what the hold kept.
The hold ends at the first `LOAD_LEVEL` that moves the watermark (`dispatch hold released: LOAD_LEVEL
moved the drop watermark`), at the frame cap (`dispatch hold released: frame cap`; at most 20000
frames from the call), or with `xrr_test_hold_dispatch 0` (`dispatch hold off`). Setting it logs
`[xrRazom][test] dispatch hold on: until frame <n>`. The peer receives no peer var while held. At
the watermark the peer logs `[xrRazom] inbound queue: dropped <n> messages that preceded LOAD_LEVEL
on the wire: NAME:count … | kept <m>: NAME:count …`, the kept part only when a `WORLD`-scoped
message survived; names are short names. `scope_survives_transition.lua` uses it.

**Send-failure hook** (registered only under the test switches).
`t.cmd("xrr_test_fail_send <TYPE> [count] [skip] [peer|any] [result]")` (H or P) lets the next `skip`
(default 0) reliable sends of `<TYPE>` on that machine through, then fails the next `count` (default
1) in `XrrRpcDispatcher::send_reliable_pkt`, after `[RPC-out]` has counted the send. `skip` reaches a
later chunk of a multi-chunk report (`1` fails its second). A send let through logs nothing.
`<TYPE>` is the row name or its short name (`PEER_PROGRESS` or `PEER_PROG`). Each fan-out connection
is one send, so `1` on a host with two peers fails only the first peer's copy. The arguments are
positional, so each one needs every one before it.
- `[peer|any]`: on the host, a peer's netid as a decimal string, `XrrPlayers():GetPeerNetidAt(i)`,
  resolved to that peer's connection when armed; only sends to that connection count toward `skip`
  and fail. `any` (either role) fills the slot without a limit. An unknown netid, a netid given on
  a peer, or a result given in this slot arms nothing and logs `![xrRazom][test] xrr_test_fail_send:
  '<peer>' is no connected peer of a hosted session (the fourth token is a peer netid or 'any'; the
  result comes fifth)`.
- `[result]`: without it (or `0`) a failed send returns false without reaching GNS and nothing else
  happens. With an `EResult` number other than `1`, GNS is still skipped, but the send reports that
  result through the real path: `![xrRazom][RPC] RELIABLE SEND FAILED <NAME> (<n> bytes) res=<result>`,
  then `xrr_reliable_send_refused`. Anything that is not a plain number, or `1`, arms nothing and
  logs `![xrRazom][test] xrr_test_fail_send: result '<x>' is not a GNS EResult number other than 1
  (OK), e.g. 25`. `3` and `8` only log the refusal. `25` (send buffer full) ends the link:
  - host: it closes that peer's connection with `ui_xrr_connection_lost` and queues it for the
    disconnect drain, once per connection (`[xrRazom][net] peer <netid>: <NAME> refused, send buffer
    full — closing the connection`). The peer is marked departing only at the drain, so until then
    fan-outs still list it and each send to it logs `RELIABLE SEND FAILED … res=8`; a further forced
    `25` to it logs its `res=25` line but no second close. The peer logs `Disconnected from host:
    ui_xrr_connection_lost`, then `session lost — running end_session on main thread (reason:
    ui_xrr_connection_lost)`.
  - peer, on its own send to the host: it closes the link at once with a linger, so what it queued
    before still reaches the host, and logs `[xrRazom][net] peer <own netid>: <NAME> to host
    refused, send buffer full — ending the session`, then the same `session lost` line. Later sends
    find no link and never reach the hook. The host logs `end_reason=1000 end_dbg='send buffer full'`,
    then `Peer disconnected: netid=<netid>`.

Each failure logs `[xrRazom][test] send of <NAME> failed by test (<n> left)`, `<NAME>` the short
name, followed by ` to peer <netid>` when armed for one. Arming logs `send failure on: next <n>
reliable send(s) of <NAME>, <skip> passed first`, followed by `, to peer <netid>` when armed for
one and `, reported as res=<result>` when given one; every arm replaces the previous one, peer and
result included. `xrr_test_fail_send off` (`send failure off`) and a session flush clear it (the
flush runs at a session's reset, so a peer's own session end clears it). Unreliable sends and relays
(`xrr_relay`, `send_raw`) never pass through it, so the relay's own refusal check is out of its reach.
**Never arm it on a `WORLD`-reach type on the host** unless the close is the point: a failed world
send to a peer that is not ready yet closes that peer with `ui_xrr_session_lost_during_load`
(`xrr_send_world_to_conn`), and with `25` the refusal has already closed it with
`ui_xrr_connection_lost`. Put `off` in `t.defer`. `poller_send_failure.lua`,
`pstor_partial_report.lua` (`skip`, not run), `fanout_one_peer_fails_3p.lua` (`peer`, not run),
`send_buffer_full.lua` (`any` and results 3, 8, 25 on both sides, not run) and
`send_buffer_full_fanout_3p.lua` (`peer` with 25, not run) use it.

**CLIENT_READY hold hook** (run, released by `0`; the frame cap not run; registered only under the test switches).
`t.cmd("xrr_test_hold_client_ready <frames>")` (H) defers every inbound `CLIENT_READY` through the
host's m_data-prime deferral (`host_holds_client_ready`, `XrrHostTransition::defer_client_ready`), so
the peer stays not Ready, with no avatar on the host, while a world-subscribed one keeps getting
`WORLD`-reach messages. Arming logs `[xrRazom][test] CLIENT_READY hold on: <n> frames from the first
held`; the frames count from the first held message (at most 20000), so it can be armed before a
transition. Each held message logs `[xrRazom][test] CLIENT_READY from peer <netid> held until frame
<n>` once. The sender's `PEER_LIVE` that arrives meanwhile is held behind it (`HOST: PEER_LIVE from
peer <netid> held behind its CLIENT_READY`), so the peer is not live and stays in the count of peers
the in-flight barrier waits on. `xrr_test_hold_client_ready 0` lifts it (`CLIENT_READY hold off`), as
does the frame cap (`CLIENT_READY hold released: frame cap`); the held messages then replay on the next live frame
(`HOST: replaying <n> deferred CLIENT_READY / PEER_LIVE`). A session flush clears it, and a host level change
drops a message held at the time; while a peer with a character is held the in-flight barrier refuses
the host's transition and save load (`peer_live_held_with_ready.lua`). A `CLIENT_READY` already deferred for the m_data prime when the
hold is armed waits too, but starts no frame cap: only `0` releases it. While it holds, the runner's wait for the peer's avatar blocks a
resumed host body, so the window is driven from outside it. Put `0` in `t.defer`.
`forced_task_during_load.lua`, `stash_spot_survives_transition.lua`, `credits_parked_during_load.lua`
and `money_relay_3p.lua`, `peer_live_held_with_ready.lua` and `redirect_keeps_barrier.lua`
use it.

**Host ends hosting.**
- Each peer gets SESSION_RESET(0). It logs `SESSION_RESET received — reason=0`
  and sets `PendingError` at once. Its link closes on the next `XrrNet` update,
  and it runs `disconnect` from a time event.
- The host's peer count is 0 at once.
- It does not re-host in this level; that latch re-arms only on the next world
  load, and only with `xrr_host_session` on.
- Peer avatar objects persist until the level unloads (UNCONFIRMED visible effect).

**Host quits** with a peer connected.
- A `quit` or bare `disconnect` ends the host's session at the unload, which sends
  `SESSION_RESET` as `EndSession` does † (the `host world unloading outside a co-op
  transition` line).
- A host that dies without unloading (a crash, a killed process): the peer sees the link
  close and runs `end_session`, then `OnSessionLost`: it sets `PendingError` = connection
  lost, then disconnects. `XrrPeering` stays true until the world unloads (UNCONFIRMED: no
  test kills the host). Detection delay UNCONFIRMED.

## 8. Moving around, level change, save/load

| Call | Role | Timing | Gotchas |
| --- | --- | --- | --- |
| `t.cmd("xrr_goto <id>")` | both, local only | sync | Stands the actor 2 m short of an **online** object, snapped to the AI graph. The actor must be alive and on foot. There is no `xrr_teleport`. |
| `XrrPlayers():SendTeleportAll(x,y,z, heading, ox,oy,oz, gvid)` | H | own actor sync, others RPC | Moves everyone on the level within `xrr_teleport_radius` (default 30, 0 = whole level) of the origin `o`. `heading >= 1e10` keeps heading. A repeat within 1.5 s and 2 m is dropped. |
| `XrrPlayers():SendTeleportRequest(...)` | P | RPC | Same arguments; the host applies and re-broadcasts it. The peer does not move until the echo arrives, and it can move the host too. |
| `db.actor:set_actor_position(v)` | both | sync | Local actor only; others see it via the state stream. |
| `ChangeLevel(pos, lvid, gvid, angle)` | H (P is forwarded) | load | See below. |
| `t.cmd("save <name>")` | H | sync | Also writes `<name>.xrr_peers`. Refused when the actor is dead. |
| `t.cmd("save x")` | P | RPC | Name ignored; asks the host for a quicksave. Needs `xrr_allow_peer_save_load` on the host; 3 s cooldown. |
| `t.cmd("load <name>")` | H | load | Refused while a peer is loading. Each peer in the save's sidecar is detached and rejoins; peers not in it are kicked. Both VMs restart (§1). |
| `t.cmd("load <name>")` | P | — | Blocked: `Load blocked: peer cannot load saves`. `load_last_save` is run by the host instead. |

**`ChangeLevel` on the host.**
- Refused, and dropped rather than queued, while any peer with a character is not
  live: `! [xrRazom] transition blocked — waiting for '<nick>'`.
- Otherwise each peer gets LOAD_LEVEL with fanned-out landing spots, and holds its
  load screen until WORLD_CREATE (up to 120 s).

**`ChangeLevel` on the peer:** it is aborted locally and sent as PEER_LEVEL_REQUEST;
the whole party moves.

**After calling `ChangeLevel`:** both VMs restart. Keep the old coroutine blocked
(`t.wait(1e6)`) so it doesn't finish and `quit` before the load.

## 9. Tasks and task shadows

**Give a task (host).**
1. Run the task's own `on_job_descr` setup first: `give_task` does not run it, and
   without it the status functor fails at stage 0.
2. Then call `task_manager.get_task_manager():give_task(task_id, giver_id)`.

Gotchas (`xrRazom/gamedata/scripts/xrr_patch_quests.script:683-732`):
- Pass a live giver; a nil or dead giver fails the task.
- A task still in `task_info`, including stage 255 waiting out its
  `repeat_timeout`, is silently not given again.
- On a peer, `give_task` only sends a quest-accept up when a dialog lock exists.

Reference each script module before using its `xr_effects` setup
(`local _ = tasks_bounty`): the effect is defined when that module loads.

| Target | Task id (Bar) | Setup |
| --- | --- | --- |
| NPC (bounty) | `bar_dolg_general_petrenko_stalker_task_3` | `xr_effects.setup_bounty_task(db.actor, nil, {"bar_dolg_general_petrenko_stalker_task_3","false","false","freedom","bandit"})`, giver `get_story_object_id("bar_dolg_general_petrenko_stalker")` |
| Item in a stash | `bar_visitors_barman_stalker_trader_task_5` | `xr_effects.drx_sl_create_quest_stash(db.actor, nil, {"bar_visitors_barman_stalker_trader_task_5","1"})`, giver `get_story_object_id("bar_visitors_barman_stalker_trader")` |

Both setups are copied from `on_job_descr` in vanilla `configs/misc/task/tm_bar.ltx`
(lines 533 and 367).
- **Bounty target:** random (a live `sim_default` freedom or bandit stalker). For a
  fixed target, set `axr_task_manager.bounties_by_id[tid] = <id>` before `give_task`
  (inferred from the functors; not run).
- **Stash target:** a random treasure box; the documents are put in it by the
  first status check.

**Complete or fail.** Call `tm:set_task_completed(id)`, `tm:set_task_failed(id)` or
`tm:set_task_cancelled(id)`. This is frame+: it sets `forced_status`, and the next
task check fires the callback, which sends FORCED_TASK. On a peer the call goes up
to the host and is rebroadcast, so receivers see it twice.

**On the peer.**
- `TASK_UPDATE` carries the target id, section and position.
- `OnPlayerTask` makes the shadow (if needed) before giving the task locally, then
  re-resolves the target on every check (500-1000 ms).
- **A shadow is made only when the target can't be resolved locally**: offline, or
  on another level. A same-level online NPC resolves to its mirror, so a random Bar
  target may produce no shadow. Pick or force an off-level target for a
  deterministic one.

Observe a shadow on the peer with:
- `local sid = _G.xrr_shadow_dedup[host_target_id]`
- `alife_object(sid)`: it is never online and not host-owned (`xrr_is_host_owned(sid) == false`)
- `task_manager.get_task_manager().task_info[tid].current_target == sid`
- the log line `[xrRazom][shadow] created section=… id=… host_id=…`

A shadow can be any class: creature, item or box. It is released when:
- superseded by a live target;
- on LOAD_LEVEL, for shadows on the entered level;
- 2 s after `JOIN_PRE_COMPLETE`, as redundant;
- recreated when the section changes or the target moves more than 2 m.

**Nothing releases a shadow when its task completes or fails.**

**Direct shadow helper** (no task needed):
`xrr_net_client.xrr_create_shadow_npc(host_id, sec, x, y, z, lvid, gvid)` returns the
shadow id. Remove it with `xrr_release_direct(id)`.

## 10. Time, weather, god mode, stats

| Call | Role | Timing | Gotchas |
| --- | --- | --- | --- |
| `level.change_game_time(d, h, m)` | H | sync + TIME_SYNC | Blocked on the peer. The peer applies forward deltas only. There is no periodic resync. |
| `level.set_time_factor(tf)` | H | TIME_SYNC if changed | Blocked on the peer. |
| `t.cmd("time_factor <x>")` | — | — | Engine slow-mo; refused for anything other than 1 while a session is active. |
| `level.set_weather("w_rain1", true)` then `XrrWorld():SendWeatherChanged(true)` | H | RPC | `set_weather` alone does **not** replicate. The weather manager overrides it at its next period change. The peer ignores weather during a surge or psi-storm. |
| `level.set_weather_fx(name)` | H | RPC | Relays itself. |
| `t.cmd("g_god 1")` | both, per machine | sync | Exists only when launched with `-dbg` (`src/xrGame/console_commands.cpp:3059`). `test.ps1` does not pass it, but the engine appends `<install>\commandline.txt`, and both local installs carry `-smap2048 -dbg` there. Check the log's `command line` line. Hits on a player apply on that player's machine, so each side needs its own. The runner turns it on at every test's `BEGIN`. |
| `db.actor:set_health_ex(1)` | both | sync | No-`-dbg` alternative: top up in a loop. |
| `t.cmd("xrr_rpc_stats 1")` | both | — | Logs `[xrRazom][RPC-out] NAME:count(bytesB) NAME/u:count(bytesB) …` once 5 s of wall time pass at a send, and `[xrRazom][RPC-stats] N frames … \| NAME:count(…)` on frames with inbound traffic. |

Notes on `xrr_rpc_stats`:
- Names are the last column (`short_name`) of each `XRR_MSG` row in `src/xrGame/xrRazom/net/xrr_msg_table.h`.
- `[RPC-out]` splits by reliability: `NAME:` counts reliable sends, `NAME/u:` unreliable ones,
  each printed only when non-zero. A type sent both ways (`VEH_ST`) shows both entries. Failed
  reliable sends are counted too. Inbound `[RPC-stats]` has no split.
- The last partial out-window is never logged: idle about 6 s before quitting.
- Fan-out counts are multiplied by the peer count.
- A line caps at 4096 characters, so a busy line can drop rare names.
- Sum the counts with `NAME:(\d+)\(` over the archived log (reliable only; `NAME/u:(\d+)\(` for
  unreliable). A generic `(\w+):(\d+)\(` parser reads an unreliable entry's name as `u`.

## 11. Recipes for the planned scenarios (untested)

**(1) Host kills near the peer while the peer is away; the peer rejoins beside the
corpses.** The host keeps the phase in a peer var. The peer's function runs twice.

```lua
host = function(t)
    local nick = <scan GetPeerNicknameAt>
    XrrPlayers():SetPeerVarOf(nick, "phase", "leave")
    t.wait_until(function() return XrrPlayers():GetPeerCount() == 0 end, 60, "peer to leave")
    -- spawn near the peer's last avatar position (record it before the leave), kill, then:
    t.wait_until(function() local o = level.object_by_id(id) return o and not o:alive() end, 10, "corpse")
    XrrPlayers():SetPeerVarOf(nick, "phase", "check")      -- pushed once it rejoins
    t.wait_until(function() return XrrPlayers():GetPeerCount() >= 1 end, 180, "peer back")
    t.wait_until(function() return XrrPlayers():GetPeerVarOf(nick, "result") ~= "" end, 120, "peer verdict")
    -- clear both keys with SetPeerVarOf(nick, key, "")
end,
peer = function(t)
    t.wait_until(function() return XrrPlayers():GetPeerVar("phase") ~= "" end, 30, "phase")
    if XrrPlayers():GetPeerVar("phase") == "leave" then
        XrrNet():EndSession()     -- XrrPeering stays true until disconnect unloads the world
        t.cmd("disconnect")
        t.wait(1e6)               -- the VM dies; the runner reconnects from the menu
    end
    -- second entry: corpses arrive with the join's world sync; xrr_goto <id> if far.
    -- In the same tick: SetPeerVar("result", ...) to report, then return.
end,
```

- The host's VM survives the peer leaving, so its coroutine just keeps polling.
- Where the peer lands on rejoin (its stored position) is UNCONFIRMED; `xrr_goto`
  to a corpse id makes it deterministic.

**(2) The host ends the session with the peer connected.**
- Host: `SetPeerVarOf(nick, "ending", "1")`, wait about 1 s, `XrrNet():EndSession()`,
  then keep testing solo (`not XrrHosting`, the world still ticks). The peer
  count is already 0, so the host's end-of-test wait passes at once.
- Peer: at its start, call `XrrNet():ClearPendingError()`. Then poll every tick,
  never inside `t.wait`:

  ```lua
  t.wait_until(function() return XrrNet():PendingError() ~= "" end, 30, "session reset")
  ```

  Then return in the same resume.
- Why `PendingError` and not `IsConnected()`: `OnSessionReset` sets `PendingError`
  synchronously during dispatch (`xrRazom/gamedata/scripts/xrr_net_client.script:839-873`).
  The link teardown only happens on the next `XrrNet` update
  (`request_session_reset`, `src/xrGame/xrRazom/net/xrr_rpc_world.cpp:1041`).
- Why `DONE` is reached: the `disconnect` comes from a `CreateTimeEvent(0)` and is
  then deferred again through the engine queue (`KERNEL:disconnect`). The level
  therefore outlives at least one `actor_on_update`, where the coroutine logs
  `DONE` and queues `quit`. This is inferred from the code; not run.
- If the coroutine misses that frame, the peer lands in the menu. The runner then
  tries to reconnect to a host that is no longer listening, and the run ends only
  at the `test.ps1` timeout, with no `DONE`. The `host quit` path is less
  predictable: use `EndSession`.

**(3) Task shadows from real tasks.**
- Host: run the setup and `give_task` from §9, then `SetPeerVarOf(nick, "task",
  tid .. "," .. target_id)`. The target id is in
  `task_manager.get_task_manager().task_info[tid].current_target`.
- Peer: `t.wait_until(function() return _G.xrr_shadow_dedup and _G.xrr_shadow_dedup[target] end, 30, "shadow")`,
  then check the §9 observations.
- For a guaranteed shadow, the target must be off the peer's level: e.g. set
  `bounties_by_id[tid]` to a stalker on another level, or let the random stash land
  elsewhere and re-roll.
- Then `set_task_completed(tid)` on the host. The shadow is **not** released by
  that; assert whatever the branch intends.

**(4) Level transition with a peer connected.** Branch on `level.name()` in both
functions:

```lua
host = function(t)
    if level.name() == "l05_bar" then
        local nick = <scan GetPeerNicknameAt>
        t.wait_until(function() return XrrPlayers():GetPeerVarOf(nick, "ready") == "1" end, 120, "peer live")
        local se = alife_object(SIMBOARD.smarts_by_names["gar_smart_terrain_3_5"].id)
        ChangeLevel(se.position, se.m_level_vertex_id, se.m_game_vertex_id, vector():set(0, 0, 0))
        t.wait(1e6)               -- VM dies with the load
    end
    -- l05_bar is gone: post-transition checks; the runner already waited for the peer here
end,
peer = function(t)
    if level.name() == "l05_bar" then XrrPlayers():SetPeerVar("ready", "1"); t.wait(1e6) end
    XrrPlayers():SetPeerVar("ready", "")
    -- post-transition checks
end,
```

- The host's runner waits for `-xrr_peers` avatars again after the new `READY`,
  and the transition holds up to 120 s.
- Raise `timeout` and `join_timeout`. `test.ps1 -TimeoutSec` covers both loads.
