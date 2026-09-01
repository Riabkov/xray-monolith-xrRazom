# GNS lane separation for QoS tiering

**Status: proposal, not started.** No lane exists in the tree today; this captures the design
discussion so it isn't re-derived from scratch if the trigger condition in §6 fires.

Motivation: two independent scars already trace back to "every reliable message shares one FIFO
stream," not to any single message's design:

- `LOAD_LEVEL` dropped behind an oversized seed burst — the send failed (buffer full) and was
  silently swallowed until fixed to log loud (`xrr_net_rpc.cpp:409-412`).
- The lease refill queued behind the join drain on the same FIFO, which is why the initial grant
  has to cover a whole drain instead of topping up incrementally
  (`docs/plans/xrr_wave5_creature_adoption.md:1459-1467`, which explicitly named
  `ConfigureConnectionLanes` as the instrument and rejected building it speculatively).

## 1. Current state

- Every send goes through `SteamNetworkingSockets()->SendMessageToConnection(conn, data, size,
  nSendFlags, nullptr)` — `xrr_net_rpc.cpp:402-421` (`send_reliable`/`send_unreliable`) plus a
  handful of direct calls in `xrr_net_manager.cpp` and `xrr_player_sync.cpp`. `nSendFlags` only
  selects reliable vs. unreliable; this API has no lane/channel parameter.
- `ConfigureConnectionLanes` is called nowhere in the tree. A connection has exactly one lane
  (lane 0) by default, so **every reliable message — regardless of `XrrMsgType` — is one ordered
  FIFO stream**, and every unreliable message shares a second, independent, unordered stream.
- That single-FIFO ordering is already load-bearing, not incidental. Two documented examples:
  - The wave-6 ownership-seam fact must precede the `PEER_GIVE_ITEM` relay it gates, and does so
    only because both ride the same reliable lane
    (`docs/plans/xrr_wave6_reparent_verb.md:2545-2551`).
  - `ITEM_MOVE`/`ITEM_STATE` ordering was flagged and closed the same way — no lane split exists,
    so lane-0 FIFO gives the guarantee for free (`docs/plans/xrr_wave6_reparent_verb.md:3854-3860`).
  - Both message pairs have since been folded into the single `ITEM_INTENT` envelope
    (`xrr_net_rpc.h:0x37`), which trivially preserves the ordering today — but it means the
    dependency is easy to lose track of if a future split separates ops that still need it.

## 2. What GNS lanes actually offer

From `isteamnetworkingsockets.h:390-461` (`ConfigureConnectionLanes`):

- Lanes have a **priority** (strict — a lane is only serviced once every lower-numbered-priority
  lane is empty) and a **weight** (bandwidth share among same-priority lanes).
- Explicitly documented limit: **"the only strong guarantee is that reliable messages on the same
  lane are delivered in the order they are sent."** Cross-lane ordering — even reliable-to-reliable
  — is not guaranteed.
- **`SendMessageToConnection` has no lane parameter.** Lanes only exist via `SendMessages()` with
  `SteamNetworkingMessage_t::m_idxLane` set per message — a different send API than the one every
  call site uses today.
- Keep lane count small (Valve: ~3 is fine, >8 is a lot). Configure once near connection start;
  lanes can be added later but never removed.

## 3. Proposed tiering

Four priority tiers, matching how the enum's own section comments already group message intent
(`xrr_net_rpc.h`):

| Lane | Priority | Example message classes | Rationale |
|---|---|---|---|
| **System** | 0 (highest) | `HELLO`, `CLIENT_READY`, `SESSION_RESET`, disconnect/handshake | Rare, tiny, latency-critical for connection health — must never queue behind gameplay traffic. |
| **Transition** | 1 | `LOAD_LEVEL`, `JOIN_PRE_COMPLETE`, `JOIN_BULK_COMPLETE`, `HOST_GAME_SAVED`, save/load requests | The exact class that has already been observed stalling behind bulk sync traffic. |
| **Gameplay** | 2 | `PLAYER_STATE`, `ITEM_INTENT`, hits (`PEER_NPC_HIT`/`NPC_HIT_PEER`/`PEER_ACTOR_HIT`), `NPC_SHOTS`/`ACTOR_SHOTS`, chat, tags | Interactive, latency-sensitive, but high in volume — should not starve System/Transition, and should not be starved by Bulk. |
| **Bulk** | 3 (lowest) | `JOIN_*` snapshot bulk (world items, entities, containers, tasks, map spots, …), `ALIFE_NPC_STATE_BULK`, `PHYS_STATE_BULK`, `CONTAINER_SNAPSHOT` | Large, either one-shot (join) or self-superseding per-tick (unreliable state) — the traffic class that caused both known scars when it shared a FIFO with something latency-sensitive. |

`ALIFE_NPC_STATE_BULK`/`PHYS_STATE_BULK` are already unreliable and self-superseding, so they only
need Bulk priority to stop crowding *reliable* Bulk traffic's bandwidth share on the wire — they
don't have an ordering stake either way.

## 4. The real risk: ordering, not throughput

Splitting lanes only pays off if no reliable message ends up depending on FIFO order relative to
another reliable message that lands on a different lane. Two dependencies are already known
(§1); there is **no exhaustive audit of the other ~150 message types** for this. Silent breakage
would look like: a `PEER_GIVE_ITEM`-class relay (now `ITEM_INTENT` op `GIVE`) arriving before the
fact it depends on, because one op family moved lanes and the other didn't — not a crash, a
one-in-N desync that's hard to reproduce.

Any lane split must therefore start from a classification pass over every message type (not just
picking "sounds urgent" vs. "sounds bulky"), checking for cross-type happens-before dependencies,
before any send call is touched.

## 5. Implementation cost

Not a config flip:

1. Every reliable/unreliable send site (`xrr_net_rpc.cpp` `send_reliable`/`send_unreliable`/
   `broadcast_*`, plus the direct `SendMessageToConnection` calls in `xrr_net_manager.cpp` and
   `xrr_player_sync.cpp`) moves from `SendMessageToConnection` to `SendMessages` with a
   `SteamNetworkingMessage_t` carrying `m_idxLane`.
2. There is no one seam to add a lane parameter to. `XrrSendChannel` was nominated here as "the
   interface all sends already funnel through" — it was not: only 16 of `xrr_net_manager_send.cpp`'s
   112 senders had a call set the four virtuals covered entirely, every other one reaching at least
   one of `send_to_host_reliable`/`_unreliable`, `send_up_or_fanout`, `route_any_to_any`,
   `send_rpc_to_conn`, `is_host` or a dummy/identity lookup — none of them on the interface. Four
   primitives (`send_to_host_reliable`/`_unreliable`, `relay_player_state_to_all_except`,
   `relay_raw_reliable_except`) also build their own packet against `SteamNetworkingSockets()`,
   bypassing `m_rpc` entirely. The interface was deleted for that reason. Lanes would have to be
   threaded through the ~14 routing primitives on `XrrNetManager` themselves, which is the bulk of
   this step's cost — growing a send interface to cover them instead is the one-implementation
   god-interface ADR-001's Option B rejects.
3. `ConfigureConnectionLanes` runs once per connection, host side, right after connect (peer-side
   lanes are independent — GNS lanes are per-direction).
4. Every `XrrMsgType` needs a lane assignment (§3) plus the ordering audit (§4).

## 6. Recommendation

Don't build this speculatively. The two known scars were each closed locally already (loud
send-failure logging; initial lease grant sized to cover a whole drain) without needing lanes.
Build it when either:

- A *new* head-of-line stall is observed that a local fix can't close cheaply, or
- A feature under active development would otherwise need its own bespoke workaround for the same
  problem (the wave5 doc's "held in reserve" framing).

If it's built, do the message-type classification + ordering audit as its own pass, before
touching any send call — that audit is the actual cost of this change, not the
`ConfigureConnectionLanes` call.
