#pragma once
#include "xrCore/_stl_extensions.h"

#include "../player/xrr_peer_data.h"
#include "../core/xrr_item_wire.h"

struct XrrWriter;
struct XrrReader;
class CInventoryItem;
class CSE_Abstract;
class CSE_ALifeItemWeapon;
class CWeapon;
class CALifeSimulator;
class CSE_InstanceRecord;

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
    // The list entry that index names (xrr_scope_section); the receiver resolves it on the live weapon.
    xr_string            scope_section;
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

    // The item's instance record (overrides, script modifiers) as CSE_InstanceRecord::write
    // bytes; empty = no record (xrr_instance_record_bytes).
    xr_vector<u8>        instance_record;

    // Local-only, never on the wire: spawn at the section defaults instead of
    // baking the zeros above.
    bool                 section_defaults { false };
    // Local-only: the InvFieldMask bits this snapshot states, for a fact merged onto a
    // record; the record's magazines change only for what is stated.
    u16                  stated_mask { u16(-1) };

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

    // The magazines and launcher into a weapon record, as far as stated_mask states
    // them; call before the record's addon flags change.
    void write_weapon_record(CSE_Abstract* se) const;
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

// A scope index travels with the section it names: a mod can reorder scopes_sect per
// save, so one position can name two optics on two machines.
void xrr_write_scope(XrrWriter& writer, u8 index, const xr_string& section);
void xrr_read_scope(XrrReader& rd, u8& index, xr_string& section);
// The section alone, for a row, whose record carries the index.
void xrr_write_scope_section(XrrWriter& writer, const xr_string& section);
void xrr_read_scope_section(XrrReader& rd, xr_string& section);

// The scope list entry the weapon's index names while the scope bit is set; empty
// otherwise, and for a modular weapon's 0, which the zero rule reads as unknown.
xr_string xrr_scope_section(const CWeapon* wpn);
// With no live weapon: the section still waiting for this copy's online, else the entry
// its index names in CWeapon::Load's list rebuilt from config.
xr_string xrr_scope_section(const CSE_ALifeItemWeapon* record);

// Call after writing another machine's index into `se`. Only the live weapon's m_scopes is
// authoritative: a live one resolves now, else the section waits for its net_Spawn
// (xrr_take_pending_scope). Replaces the id's entry; an empty section drops it.
void xrr_queue_scope_section(CSE_Abstract* se, const xr_string& section);
// The id is leaving the registry; ids recycle.
void xrr_forget_pending_scope(u16 id);

// A weapon record's ammo, decoded. With the record in grenade mode a_elapsed / ammo_type
// hold the launcher and the primary is recorded nowhere (primary_known false, count 0).
struct XrrWeaponRecord
{
    u16  primary_count { 0 };
    u8   primary_type  { 0 };
    bool primary_known { true };
    u8   gl_grenades   { 0 };      // packed like XrrItemSnapshot::gl_grenades
    bool gl_mode       { false };
    u8   fire_mode     { 0 };
};
XrrWeaponRecord xrr_read_weapon_record(CSE_Abstract* se);

// The normal-mode layout, grenade mode cleared; a launcher weapon not online drops its
// blob. No-op when the record already says so. The mode is applied on the live object.
// Never for a row of a live weapon, whose fresh blob needs the export's layout.
void xrr_write_weapon_record_normal_layout(CSE_Abstract* se, u16 primary_count, u8 primary_type, u8 gl_grenades);

// Peer: a mirror NPC's client-only prop attach (a head torch). No-op elsewhere.
void xrr_apply_mirror_item_attached(CInventoryItem* itm, bool attached);

// An instance record as the bytes snapshots, facts and PeerDb carry: CSE_InstanceRecord::write's
// frame, empty for an empty record, so equal records compare equal as bytes.
xr_vector<u8> xrr_instance_record_bytes(const CSE_InstanceRecord& record);
// An empty vector clears the record; read() itself turns damaged bytes into an empty record.
void xrr_instance_record_from_bytes(const xr_vector<u8>& bytes, CSE_InstanceRecord& record);
