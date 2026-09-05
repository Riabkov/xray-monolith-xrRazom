#pragma once
#include "xrCore/_stl_extensions.h"

#include "../player/xrr_peer_data.h"   // PeerInventoryItem (the ledger entry below)

struct XrrWriter;
struct XrrReader;
class CInventoryItem;

// Serializable snapshot of a single inventory item — wire format used by
// CONTAINER_SNAPSHOT (all kinds) and the ITEM_INTENT ops that carry an item
// (TAKE / PUT / DETACH_ADDON / UNLOAD / BUY / SELL / GIVE).
//
// Captures everything needed to re-create an item on the peer with the same
// attached state the host sees: condition, magazine count + loaded ammo type,
// food uses, weapon addons (scope/silencer/GL bitfield), and installed upgrades.
//
// ammo_count is the box-stack size for CWeaponAmmo (m_boxCurr).
// ammo_elapsed is the loaded-magazine count for CWeaponMagazined (iAmmoElapsed).
// They're never both meaningful on the same item — only one is set per snapshot.
// ammo_type is the selected/loaded ammo index (CWeapon::m_ammoType, into
// m_ammoTypes) — meaningful only alongside ammo_elapsed; 0 otherwise.
struct XrrItemSnapshot
{
    // The SHARED id of the item this snapshot describes (§2): the object's own
    // id IS the shared id, on host and peer alike. 0xFFFF = not set — the
    // reader falls back to whatever matching it used before item_id existed.
    u16                  item_id        { u16(-1) };
    xr_string            section;
    float                condition      { 1.0f };
    u16                  ammo_count     { 0 };
    u16                  ammo_elapsed   { 0 };
    u8                   ammo_type      { 0 };
    u8                   remaining_uses { 0 };
    u8                   addon_state    { 0 };
    // Underbarrel GL state, packed (type<<6 | count) like the engine's
    // a_elapsed_grenades byte. 0 = empty/no GL. Captured mode-aware in from_item
    // (the GL/primary magazines swap in grenade mode — see GetCanonicalMagazines).
    u8                   gl_grenades    { 0 };
    xr_vector<xr_string> upgrades;

    // Opaque per-item Lua se_object blob (parts/PDA-info/disguise/…), already
    // serialized by xrr_capture_item_se_blob at from_item time (capture needs a
    // lua_State, which write()/read() don't have). Empty for items with no
    // se_object data. Applied to the freshly-spawned CSE via apply_se_data_to_cse.
    // Only the item's HOLDER may state it: the m_data half is a complete set, so
    // a capture taken where those entries do not live deletes all of them. A
    // snapshot of the other machine's item is taken with matcher_of, which
    // leaves this empty.
    xr_vector<u8>        se_data_blob;

    // Local-only, never on the wire: this snapshot describes no captured item —
    // spawn at the SECTION defaults (full ammo box from the CSE ctor, the
    // weapon's ltx ammo_elapsed) instead of baking the zeros above. Used by the
    // arena-loadout client spawn (xrr_spawn_section_into_actor); a zeroed bake
    // there produced 0-round ammo boxes and an empty G36.
    bool                 section_defaults { false };

    // Wire layout:
    //   w_u16(item_id)
    //   w_str(section) w_f32(condition) w_u16(ammo_count) w_u16(ammo_elapsed)
    //   w_u8(ammo_type) w_u8(remaining_uses) w_u8(addon_state) w_u8(gl_grenades)
    //   w_u8(upg_count) [w_str(upgrade)]*
    //   w_u8(has_se_data) [w_u16(len) bytes]?
    void write(XrrWriter& w) const;

    // Returns false if the reader ran out of bytes mid-snapshot.
    bool read(XrrReader& r);

    // Captures from a live item. Returns a default snapshot (empty section)
    // when itm == nullptr — callers writing fixed-length lists can include
    // placeholders without special-casing. The blob is a Lua pcall per call, so
    // a caller that will not send or apply it says so.
    static XrrItemSnapshot from_item(CInventoryItem* itm, bool with_se_data = true);

    // An intent naming the OTHER machine's item, matched by id + section at the
    // receiver: no blob by construction, so it can never state a set for an
    // item this machine does not hold.
    static XrrItemSnapshot matcher_of(CInventoryItem* itm) { return from_item(itm, false); }

    // Restores onto a live item. Applies in order: condition, ammo, uses,
    // addon_state (+InitAddons), upgrades. Upgrades are installed via the
    // alife inventory_upgrade_manager so they propagate to the server entity.
    void apply_to(CInventoryItem* itm) const;

    // Re-stores the per-item se_object blob under item_id (via se_save_var).
    // Call right after spawn, before the online object materialises — the CSE
    // must exist (se_save_var needs alife_object(item_id)). No-op when empty.
    void apply_se_data_to_cse(u16 item_id) const;
};

// Snapshot → PeerDb ledger entry. ONE mapping, two authors: the peer reporting
// its own acquisition (ITEM_INTENT ADD) and the host recording a transfer it
// performed itself. Two hand-written copies of this field list is how the
// ledger's two writers drift apart.
PeerInventoryItem xrr_peer_item_from_snapshot(u32 peer_item_id,
                                              const XrrItemSnapshot& snap,
                                              u8 slot, u8 place);
