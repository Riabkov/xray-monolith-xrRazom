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

## Container reconcile scopes (XrrSnapKind)

`xrr_reconcile_set` (`sync/xrr_container_sync.h`) is one id-keyed reconcile for
every container-like owner. The kind fixes three things at once, so the function
needs no boolean parameters:

| kind | census | release scope | owner tail |
| --- | --- | --- | --- |
| `Box` | `CInventoryBox::m_items` | same as census | — |
| `Corpse` | `CInventoryOwner::m_all` | same as census | money + `death_dropped` |
| `Npc` | `CInventoryOwner::m_all` | `m_ruck` ONLY | money |

The `Npc` release scope is what makes per-item exclusions unnecessary: a
mirror's equipped weapon, its registry-owned `device_torch` and its
outfit/helmet are all SLOTTED, so a ruck-only release never touches them. A host
item that pairs OUTSIDE the release scope is kept untouched.

---

## Peer release-gate ownership

`xrr_peer_release_blocked_se` (`core/xrr_engine_bridge.h`) decides whether a
Lua-facing release on a peer targets something the host owns:

| `ID_Parent` | host-owned? | why |
| --- | --- | --- |
| `0` | no | the peer's own inventory, exactly as on create |
| not `0xFFFF` | yes | inside something that is not the peer's actor |
| `0xFFFF` | only if the host voiced it here | seed cargo, a mirror creature, or a peer avatar |

Parentage alone cannot decide the third row. A parentless entity is just as
often a leftover in the peer's own save, and the one-shot scripts that clean
those up mark themselves done whether or not the release took — so a wrong block
strands the entity permanently.

---

## ITEM_INTENT wire layout

Peer-originated per-item report, read by `xrr_handle_inv_item_op`
(`net/xrr_rpc_player_sync.cpp`). The op byte is first; each op's body follows.
`XrrItemIntentOp` in `net/xrr_net_rpc.h` is the full op list.

```
u8  op          // XrrItemIntentOp
u32 item_id     // the SHARED id
ADD:    XrrItemSnapshot + u8 slot + u8 place
REMOVE: u8 reason (XrrInvRemoveReason)
MUTATE: u16 field_mask + per-bit fields in InvFieldMask order
```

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

A trader's stock rides `CONTAINER_OPEN` / `CONTAINER_SNAPSHOT` with
kind=`Npc`; buying and selling are `ITEM_INTENT` ops (`XRR_INTENT_BUY` /
`XRR_INTENT_SELL`); the host's resulting transfer goes out as an ordinary
`ITEM_MOVE` from the ownership seam. A mirror NPC's inventory likewise arrives
as `CONTAINER_SNAPSHOT` kind=`Npc`. Looking for a `TRADE_*` row in
`xrr_msg_table.h` finds nothing because there is nothing to find.

---

## xrr_spike_move console command

Peer-side exercise of `xrr_move_item`'s detach-to-world arm
(`sync/xrr_possession.cpp`):

| form | target |
| --- | --- |
| `xrr_spike_move` | the nearest mirror's first movable item |
| `xrr_spike_move <host_id>` | exactly this host id |

What it proves is not the success line but whether the item is STILL THERE on
the next frame — that is what the destroy exemption buys.
