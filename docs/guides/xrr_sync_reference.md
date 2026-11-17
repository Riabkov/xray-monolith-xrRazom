# xrRazom sync reference

Tables and wire layouts that used to sit in header comments. They live here so
the declarations stay inside the project's few-lines-per-comment rule; each site
points at the section it needs by name.

---

## Possession transfer events

`xrr_transfer_item` (`sync/xrr_possession.h`) moves a live online item between
parents using the same vanilla events the script layer already uses:

| direction | events | engine entry point |
| --- | --- | --- |
| ground → owner | `GE_OWNERSHIP_TAKE` | `Game().SendPickUpEvent` |
| owner → owner | `GE_TRADE_SELL` + `GE_TRADE_BUY` | `transfer_item` |
| owner → world | `GE_OWNERSHIP_REJECT` + `GE_CHANGE_POS` | `drop_item_and_teleport` |

`new_parent == 0xffff` means the world, and `world_pos` is then mandatory. The
default `world_lvid` / `world_gvid` keep whatever the engine's detach left,
because nothing else in single-player ever corrects it.

`xrr_move_item` is the peer-side counterpart and shares this vocabulary.

---

## Peer release-gate ownership

`xrr_peer_release_blocked_se` (`core/xrr_engine_bridge.h`) decides whether a
Lua-facing release on a peer targets something the host owns:

| `ID_Parent` | host-owned? | why |
| --- | --- | --- |
| `0` | no | the peer's own inventory, exactly as on create |
| not `0xFFFF` | yes | inside something that is not the peer's actor |
| `0xFFFF` | only if the host voiced it here | a row-built non-item, seed cargo, a mirror or corpse, or a peer avatar |

Parentage alone cannot decide the third row. A parentless entity is just as
often a leftover in the peer's own save, and the one-shot scripts that clean
those up mark themselves done whether or not the release took — so a wrong block
strands the entity permanently.

---

## ITEM_INTENT wire layout

The op byte (`XrrItemIntentOp`, `net/xrr_net_rpc.h`) is first and picks the reader in
`dispatch_item_intent_up` / `_down` (`net/xrr_net_rpc.cpp`). Every op goes peer → host except `GIVE`, which the host
also sends to the recipient. Most writers send through `send_up_or_fanout`, which would fan out from the
host, but only the host has readers for them; a peer handles `GIVE` alone and drops the rest (`ITEM_INTENT sub %u has no case on the peer`). "container reader" is `xrr_handle_container_intent`
(`net/xrr_rpc_npc_trade.cpp`); `kind` is the container kind byte.

```
u8  op                  // XrrItemIntentOp
ADD (0):          u32 item_id, XrrItemSnapshot, u8 slot, u8 place
REMOVE (1):       u32 item_id, u8 reason (XrrInvRemoveReason)
MUTATE (2):       u32 item_id, u16 field_mask, per-bit fields in InvFieldMask order
TAKE_GROUND (3):  str section, vec3 pos, u32 shared_id
DROP (4):         vec3 pos, u32 lvid, u16 gvid, u32 shared_id, XrrItemSnapshot
TAKE (5):         u8 kind, u32 cont, u16 n, {u16 id, str section} x n
PUT (6):          u8 kind, u32 cont, XrrItemSnapshot
DETACH_ADDON (7): u8 kind, u32 cont, u8 addon (0 scope, 1 silencer, 2 launcher), matcher snapshot
UNLOAD (8):       u8 kind, u32 cont, matcher snapshot   // kind 2 = ground: cont is the weapon's own id
BUY (9), SELL (10): u32 npc, XrrItemSnapshot
GIVE (11):        u64 sender (0 = host), u64 target, str nick (empty = quiet grant), XrrItemSnapshot
DISASSEMBLE (12): u8 kind, u32 cont, u16 item, str section, str tool
CONTAINER_MUTATE (13): u8 kind, u32 cont, u16 item, u16 field_mask, fields
```

| Op | Reader |
| --- | --- |
| ADD, REMOVE, MUTATE | `xrr_handle_inv_item_op` (`net/xrr_rpc_player_sync.cpp`) |
| TAKE_GROUND | `xrr_handle_player_item_pickup` |
| DROP | `xrr_handle_player_item_drop` |
| TAKE, PUT, DETACH_ADDON, UNLOAD, DISASSEMBLE, CONTAINER_MUTATE | container reader (`CONTAINER_MUTATE` accepts uses, condition and `SE_DATA` only) |
| BUY, SELL | `xrr_handle_trader_intent` |
| GIVE | `host_give_item` on the host; the recipient's `peer_receive_gift` spawns it with `xrr_spawn_gift_into_actor` |

`GIVE` reaches the recipient from the host's relay in `host_give_item`, from the host-as-giver
path in `xrr_host_item_intent_give`, and from `xrr_item_intent_gift_section` (item id 0xFFFF: the recipient
spawns its own copy).

The field order for `MUTATE` has exactly one definition,
`xrr_read_inv_fields` / `xrr_write_inv_fields`, shared with `ITEM_STATE` going
the other way. `SE_DATA` is the variable-length blob and is always LAST;
`GL_GRENADES` is read after `AMMO_TYPE` despite its higher bit, since no message
combines GL with SE_DATA.

---

## PLAYER_GRENADE_THROW wire

```
u64 sender_netid
u32 grenade_id
str section
f32 x3 origin
f32 x3 velocity
```

`grenade_id` is vestigial peer → host — the thrower's own in-hand fake, already
destroyed by `CMissile::Throw` — and host-canonical host → peers. The host is
the only minter: it spawns the flying missile and relays the re-stamped packet
to EVERY peer, the originator included, so the thrower is just another receiver.

---

## Trade has no message slots

A trader's stock is already on the peer, as rows and item facts. Opening trade
sends `CONTAINER_OPEN` kind=`Npc`, and the host's `CONTAINER_READY` reply carries
the trade profile and money, never items
([world_sync_objects.md](world_sync_objects.md#boxes-corpses-and-traders)).
Buying and selling are `ITEM_INTENT` ops (`XRR_INTENT_BUY` / `XRR_INTENT_SELL`);
the host's resulting transfer goes out as an ordinary `ITEM_MOVE` from the
ownership seam. Looking for a `TRADE_*` row in `xrr_msg_table.h` finds nothing
because there is nothing to find.
