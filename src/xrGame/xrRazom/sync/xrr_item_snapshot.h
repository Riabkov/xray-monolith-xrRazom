#pragma once
#include "xrCore/_stl_extensions.h"

#include "../player/xrr_peer_data.h"

struct XrrWriter;
struct XrrReader;
class CInventoryItem;
class CSE_Abstract;
class CALifeSimulator;

// One inventory item's state on the wire, enough to re-create it with the
// attached state the host sees.
struct XrrItemSnapshot
{
    // The object's own id, shared by host and peer; 0xFFFF = not set.
    u16                  item_id        { u16(-1) };
    xr_string            section;
    float                condition      { 1.0f };
    // ammo_count is a CWeaponAmmo box stack; ammo_elapsed a magazine's rounds, with
    // ammo_type its m_ammoTypes index. Never both set.
    u16                  ammo_count     { 0 };
    u16                  ammo_elapsed   { 0 };
    u8                   ammo_type      { 0 };
    u8                   remaining_uses { 0 };
    u8                   addon_state    { 0 };
    // CWeapon::m_cur_scope, an index into the weapon's scope list; 0 = none.
    u8                   scope_index    { 0 };
    // Packed (type<<6 | count) like a_elapsed_grenades; 0 = empty or no GL.
    u8                   gl_grenades    { 0 };
    u8                   fire_mode      { XRR_WPN_MODE_UNSTATED };
    u8                   gl_mode        { XRR_WPN_MODE_UNSTATED };
    xr_vector<xr_string> upgrades;
    // Bone-attached to its owner. Applied only on a peer, to a mirror NPC's item;
    // never diffed or persisted.
    bool                 attached       { false };

    // Lua se_object blob, captured in from_item (serialization needs a lua_State).
    // Only the item's holder may state it: the m_data half is a complete set, so a
    // capture taken elsewhere deletes every entry.
    xr_vector<u8>        se_data_blob;

    // Local-only, never on the wire: spawn at the section defaults instead of
    // baking the zeros above.
    bool                 section_defaults { false };

    void write(XrrWriter& writer) const;

    bool read(XrrReader& rd);

    // An empty snapshot for nullptr. The blob costs a Lua pcall; pass false when it
    // will not be sent or applied.
    static XrrItemSnapshot from_item(CInventoryItem* itm, bool with_se_data = true);

    // For the other machine's item: no blob, so it can never state a set for an
    // item this machine does not hold.
    static XrrItemSnapshot matcher_of(CInventoryItem* itm) { return from_item(itm, false); }

    void apply_to(CInventoryItem* itm) const;

    // Call right after spawn: the CSE must exist, and the object not be online yet.
    void apply_se_data_to_cse(u16 item_id) const;

    // The engine fields net_Spawn reads; for a CSE that is not online.
    void bake_into_cse(CSE_Abstract* se) const;
};

// The only snapshot-to-ledger mapping; both ledger writers go through it. By value
// so a caller done with the snapshot can std::move it in.
PeerInventoryItem xrr_peer_item_from_snapshot(u32 peer_item_id,
                                              XrrItemSnapshot snap,
                                              u8 slot, u8 place);

// Callers still queue xrr_defer_item_props. xrr_requested_id must be free: a taken
// id asserts in the generator.
CSE_Abstract* xrr_spawn_item_with_snapshot(CALifeSimulator* alife,
                                           const XrrItemSnapshot& snap,
                                           const Fvector& pos, u32 lvid, u16 gvid,
                                           u16 parent_id,
                                           u16 xrr_requested_id = u16(-1));

// Peer: a mirror NPC's client-only prop attach (a head torch). No-op elsewhere.
void xrr_apply_mirror_item_attached(CInventoryItem* itm, bool attached);
