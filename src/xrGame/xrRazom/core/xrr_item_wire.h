#pragma once
// Wire vocabulary of the item messages: ITEM_REMOVE's reason, ITEM_INTENT's op,
// container kind and remove reason, and the field mask ITEM_INTENT MUTATE and
// ITEM_STATE share.
#include "xrCore/_types.h"

// Reason byte for ITEM_REMOVE; every reason releases the local copy.
enum XrrItemRemoveReason : u8
{
    XRR_ITEM_REMOVE_DESTROY = 0,  // entity genuinely destroyed → peer releases its copy
    XRR_ITEM_REMOVE_RETIRE  = 2,  // dropper's local copy is a phantom (drop id not preserved)
    // A quest turn-in consumed an avatar-held item: DESTROY to the receiver, and no
    // owner echo will come.
    XRR_ITEM_REMOVE_CONSUME = 3,
};

// Op byte for ITEM_INTENT. 0-2 report the peer's own inventory (PeerDb); 3+ are
// verbs whose entity half the host performs.
enum XrrItemIntentOp : u8
{
    XRR_INTENT_ADD          = 0,
    XRR_INTENT_REMOVE       = 1,
    XRR_INTENT_MUTATE       = 2,
    XRR_INTENT_TAKE_GROUND  = 3,   // pick up a free-standing world item
    XRR_INTENT_DROP         = 4,   // drop to the ground
    XRR_INTENT_TAKE         = 5,   // out of a container
    XRR_INTENT_PUT          = 6,   // into a container
    XRR_INTENT_DETACH_ADDON = 7,   // off a container-held weapon
    XRR_INTENT_UNLOAD       = 8,   // a container-held weapon, or one on the ground (kind 2)
    XRR_INTENT_BUY          = 9,
    XRR_INTENT_SELL         = 10,
    XRR_INTENT_GIVE         = 11,  // host relays to the recipient
    XRR_INTENT_DISASSEMBLE  = 12,  // a container-held item
    // A report of a field the peer ALREADY wrote on a container-held item, not a request.
    // Payload: kind u8, cont_id u32, item_id u16, mask u16, then xrr_write_inv_fields.
    XRR_INTENT_CONTAINER_MUTATE = 13,
};

// The `kind` byte after the op on every container ITEM_INTENT. 0/1 match XrrSnapKind
// Box/Corpse but 2 does not: here it is GROUND (UNLOAD only; the id is the weapon's own).
enum XrrIntentContKind : u8 { XRR_CONT_BOX = 0, XRR_CONT_CORPSE = 1, XRR_CONT_GROUND = 2, XRR_CONT_NONE = 0xFF };

// Reason byte on ITEM_INTENT REMOVE. The host decides whether to destroy from the
// entity's PARENT (still this peer's avatar), never from this byte.
enum XrrInvRemoveReason : u8
{
    XRR_INV_RM_CONSUMED    = 0,  // eatable husk / addon absorbed into a weapon
    XRR_INV_RM_DEPLETED    = 1,  // emptied ammo box, degraded-to-zero, alife release
    XRR_INV_RM_TRANSFERRED = 2,  // moved out by a drop, a gift or a host-stated move
};

// Field-mask bits for the ITEM_INTENT MUTATE payload; the values are wire format.
// Only fields whose bit is set follow (op, peer_item_id, mask).
enum InvFieldMask : u16
{
    INV_F_CONDITION      = 0x0001,  // f32 — peer-side current condition
    INV_F_COUNT          = 0x0002,  // u16 — CWeaponAmmo box stack
    INV_F_AMMO_ELAPSED   = 0x0004,  // u16 — CWeaponMagazined loaded magazine
    INV_F_ADDON_STATE    = 0x0008,  // u8 addon_state (scope/silencer/GL bits)
                                    // + u8 scope_index, u8 len + scope section (xrr_write_scope)
    INV_F_SLOT           = 0x0010,  // u8  — inventory slot (0xFF unslotted)
    INV_F_PLACE          = 0x0020,  // u8  — eItemPlace
    INV_F_REMAINING_USES = 0x0040,  // u8  — CEatableItem uses
    INV_F_UPGRADES       = 0x0080,  // u8 cnt + sz-prefixed string[] — full list resend
    INV_F_AMMO_TYPE      = 0x0100,  // u8  — CWeapon::m_ammoType (loaded ammo index)
    INV_F_SE_DATA        = 0x0200,  // flag-gated se_object blob (parts/…). Read LAST.
    INV_F_GL_GRENADES    = 0x0400,  // u8  — underbarrel GL packed byte (type<<6 | count).
                                    // Read right after AMMO_TYPE, before SE_DATA.
    INV_F_FIXED          = 0x0800,  // u8  — physics shell pinned; when set, the host's pose
                                    // follows (pos + euler, 6 f32). Host → all only, alone
                                    // in its mask. Read after GL_GRENADES, before SE_DATA.
    INV_F_ATTACHED       = 0x1000,  // u8  — bone-attached to its owner (CAttachableItem).
                                    // Host → peer only, applied to a mirror NPC's item.
                                    // Read after FIXED, before SE_DATA.
    INV_F_INSTANCE       = 0x2000,  // the item's whole instance record (CSE_InstanceRecord::write
                                    // bytes), as a blob field; empty = no record. Read after
                                    // ATTACHED, before SE_DATA.
};
