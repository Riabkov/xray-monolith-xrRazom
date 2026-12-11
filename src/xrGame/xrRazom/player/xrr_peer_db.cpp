#include "stdafx.h"
#include "xrr_peer_db.h"
#include "../net/xrr_net_rpc.h"
#include "../sync/xrr_peer_pstor.h"
#include "../sync/xrr_peer_mdata.h"
#include "../sync/xrr_possession.h"
#include "../sync/xrr_item_se_data.h"
#include "../core/xrr_item_wire.h"
#include "../ai/xrr_ai_flags.h"
#include "inventory_space.h"
#include <cctype>

// The only case fold for m_db keys: a key built any other way misses silently.
xr_string XrrPeerDb::to_lower(pcstr text)
{
    xr_string out(text);
    for (auto& character : out)
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    return out;
}

PeerPlayerData* XrrPeerDb::find(pcstr nickname)
{
    if (!nickname || !nickname[0]) return nullptr;
    auto it = m_db.find(to_lower(nickname));
    return it != m_db.end() ? &it->second : nullptr;
}

const PeerPlayerData* XrrPeerDb::find(pcstr nickname) const
{
    if (!nickname || !nickname[0]) return nullptr;
    auto it = m_db.find(to_lower(nickname));
    return it != m_db.end() ? &it->second : nullptr;
}

bool XrrPeerDb::has(pcstr nickname) const
{
    if (!nickname || !nickname[0]) return false;
    return m_db.count(to_lower(nickname)) > 0;
}

PeerPlayerData& XrrPeerDb::ensure(pcstr nickname, u64 netid)
{
    xr_string key = to_lower(nickname);
    auto it = m_db.find(key);
    if (it != m_db.end())
    {
        it->second.netid     = netid;
        it->second.connected = true;
        return it->second;
    }
    PeerPlayerData pd;
    pd.nickname  = nickname;
    pd.netid     = netid;
    pd.connected = true;
    auto res = m_db.emplace(key, std::move(pd));
    return res.first->second;
}

void XrrPeerDb::mark_disconnected(pcstr nickname, u64 game_time_ms)
{
    PeerPlayerData* pd = find(nickname);
    if (!pd) return;
    pd->connected     = false;
    pd->proxy_host_id = 0;
    // 0 = no alife clock yet; keep the old stamp rather than sort this peer oldest.
    if (game_time_ms)
        pd->last_seen = game_time_ms;
}

bool XrrPeerDb::rename(pcstr old_nickname, pcstr new_nickname)
{
    if (!old_nickname || !old_nickname[0] || !new_nickname || !new_nickname[0])
        return false;

    const xr_string old_key = to_lower(old_nickname);
    const xr_string new_key = to_lower(new_nickname);

    auto it = m_db.find(old_key);
    if (it == m_db.end()) return false;

    if (old_key == new_key)
    {
        it->second.nickname = new_nickname;
        return true;
    }

    if (m_db.count(new_key) > 0) return false;

    auto node  = m_db.extract(it);
    node.key() = new_key;
    auto res   = m_db.insert(std::move(node));
    res.position->second.nickname = new_nickname;
    return true;
}

void XrrPeerDb::capture_player_state(pcstr nickname, u16 mask,
                                     const Fvector& pos, float yaw, float aim_yaw,
                                     float health, float radiation)
{
    PeerPlayerData* pd = find(nickname);
    if (!pd) return;

    if (mask & AI_POS)    pd->last_pos   = pos;
    if (mask & AI_YAW)    pd->last_yaw   = yaw;
    if (mask & AI_AIM)    pd->last_aim_yaw = aim_yaw;
    if (mask & AI_HEALTH) pd->health     = health;
    if (mask & PLAYER_RADIATION) pd->radiation = radiation;
}

// 0xFFFF changes nothing: the join seed is sent before the restore with bare
// slots, and unequips arrive as ITEM_INTENT.
static void patch_worn_slot(std::unordered_map<u32, PeerInventoryItem>& inv,
                            u16 item_id, u8 target_slot)
{
    if (item_id == u16(-1)) return;
    auto found = inv.find(item_id);
    if (found == inv.end()) return;
    for (auto& kv : inv)
    {
        auto& it = kv.second;
        if (it.place == eItemPlaceSlot && it.slot == target_slot && kv.first != item_id)
        { it.place = eItemPlaceRuck; it.slot = 0xFF; }
    }
    found->second.place = eItemPlaceSlot;
    found->second.slot  = target_slot;
}

void XrrPeerDb::capture_player_equipped(pcstr nickname,
                                        pcstr visual, pcstr armor, pcstr helmet,
                                        pcstr detector, pcstr weapon,
                                        u8 slot, u8 addon, s8 fire_mode, u8 gl_mode,
                                        u16 weapon_item_id, u16 outfit_item_id,
                                        u16 helmet_item_id, u8 lights)
{
    PeerPlayerData* pd = find(nickname);
    if (!pd) return;

    // An empty field means the sender couldn't resolve it, never "unequipped".
    if (visual && visual[0])  pd->visual         = visual;

    if (armor && armor[0])   pd->armor_section  = armor;
    if (helmet && helmet[0]) pd->helmet_section = helmet;
    patch_worn_slot(pd->inventory, outfit_item_id, OUTFIT_SLOT);
    patch_worn_slot(pd->inventory, helmet_item_id, HELMET_SLOT);
    // The detector is pose state (whatever is in hand), not placement: never
    // patch the inventory from it.
    if (detector && detector[0]) pd->detector_section = detector;
    if (weapon && weapon[0])  pd->weapon_section  = weapon;

    pd->active_slot = slot;
    pd->addon_state = addon;
    pd->lights      = lights;

    // Each weapon's record holds its modes as of its last time in hand. A fire_modes
    // upgrade or a GL detach out of hand is caught only on the next draw.
    auto wpn = pd->inventory.find(weapon_item_id);
    if (wpn != pd->inventory.end())
    {
        if (static_cast<u8>(fire_mode) != XRR_WPN_MODE_UNSTATED)
            wpn->second.fire_mode = static_cast<u8>(fire_mode);
        wpn->second.gl_mode = gl_mode;
    }
    Msg("[xrRazom][PeerDb] capture_equipped nick=%s armor=%s(%u) helmet=%s(%u) weapon=%s slot=%u",
        nickname, armor ? armor : "", outfit_item_id, helmet ? helmet : "", helmet_item_id,
        weapon ? weapon : "", slot);
}

void XrrPeerDb::capture_quickslots(pcstr nickname, const xr_string slots[4])
{
    PeerPlayerData* pd = find(nickname);
    if (!pd) return;
    for (int i = 0; i < 4; ++i)
        pd->quick_slots[i] = slots[i];
}

void XrrPeerDb::store_inventory(pcstr nickname, const xr_vector<PeerInventoryItem>& items)
{
    PeerPlayerData* pd = find(nickname);
    if (!pd) return;
    pd->inventory.clear();
    pd->inventory.reserve(items.size());
    for (const auto& it : items)
    {
        // The take / drop seams' key; a kept transient item is a phantom every
        // later join restores.
        if (xrr_section_is_untracked(it.section.c_str())) continue;
        pd->inventory[it.peer_item_id] = it;
    }
    pd->bolts_await_report = false;
    Msg("[xrRazom][PeerDb] store_inventory nick=%s items=%u stored=%u",
        nickname, (u32)items.size(), (u32)pd->inventory.size());
}

void XrrPeerDb::on_item_add(pcstr nickname, u32 peer_item_id,
                            const PeerInventoryItem& item)
{
    PeerPlayerData* pd = find(nickname);
    if (!pd) return;
    if (xrr_section_is_untracked(item.section.c_str())) return;
    PeerInventoryItem stored = item;
    stored.peer_item_id = peer_item_id;
    // A respawn's ADDs go out before the peer's m_data prime.
    const auto prior = pd->inventory.find(peer_item_id);
    if (prior != pd->inventory.end() && prior->second.section == item.section)
        xrr_se_blob_keep_mdata(stored.se_data_blob, prior->second.se_data_blob);
    pd->inventory[peer_item_id] = std::move(stored);
}

void XrrPeerDb::on_item_remove(pcstr nickname, u32 peer_item_id)
{
    PeerPlayerData* pd = find(nickname);
    if (!pd) return;
    pd->inventory.erase(peer_item_id);
}

void XrrPeerDb::on_item_mutate(pcstr nickname, u32 peer_item_id,
                               u16 field_mask, const PeerInventoryItem& diff)
{
    PeerPlayerData* pd = find(nickname);
    if (!pd) return;
    auto it = pd->inventory.find(peer_item_id);
    if (it == pd->inventory.end()) return;
    auto& dst = it->second;
    if (field_mask & INV_F_CONDITION)      dst.condition      = diff.condition;
    if (field_mask & INV_F_COUNT)          dst.count          = diff.count;
    if (field_mask & INV_F_AMMO_ELAPSED)   dst.ammo_elapsed   = diff.ammo_elapsed;
    if (field_mask & INV_F_AMMO_TYPE)      dst.ammo_type      = diff.ammo_type;
    if (field_mask & INV_F_GL_GRENADES)    dst.gl_grenades    = diff.gl_grenades;
    if (field_mask & INV_F_ADDON_STATE)
    {
        dst.addon_state   = diff.addon_state;
        dst.scope_index   = diff.scope_index;
        dst.scope_section = diff.scope_section;
    }
    if (field_mask & INV_F_SLOT)           dst.slot           = diff.slot;
    if (field_mask & INV_F_PLACE)          dst.place          = diff.place;
    if (field_mask & INV_F_REMAINING_USES) dst.remaining_uses = diff.remaining_uses;
    if (field_mask & INV_F_UPGRADES)       dst.upgrades       = diff.upgrades;
    if (field_mask & INV_F_INSTANCE)       dst.instance_record = diff.instance_record;
    // An empty field states nothing; a clear arrives as a blob with the m_data pair.
    if ((field_mask & INV_F_SE_DATA) && !diff.se_data_blob.empty())
    {
        xr_vector<u8> blob = diff.se_data_blob;
        xrr_se_blob_keep_mdata(blob, dst.se_data_blob);
        dst.se_data_blob = std::move(blob);
    }
}

void XrrPeerDb::clear()
{
    m_db.clear();
    m_loaded_host_car  = u16(-1);
    m_loaded_host_seat = 0;
}

// Sidecar format

static const u32 XRR_PEERS_MAGIC   = 0x52525058;
// Fields since v12 are appended to the per-peer record, so an older record reads
// as a prefix. Exceptions: v14 replaced v12's single mdata blob with a per-key
// map; v16 dropped the torch section; v18 moved the fire and GL mode into the items.
static const u32 XRR_PEERS_VERSION        = 21;
static const u32 XRR_PEERS_VERSION_MIN    = 12;   // v1.3
static const char XRR_PEERS_EXT[]  = ".xrr_peers";
// A trailer after the records, not a version bump: every loader stops after `count` records,
// while an older one rejects a newer version's whole file.
static const u32 XRR_PEERS_HOST_SEAT_TAG = 0x54414553;  // "SEAT"

bool XrrPeerDb::has_any_character() const
{
    for (const auto& kv : m_db)
        if (kv.second.has_character) return true;
    return false;
}

void XrrPeerDb::save(pcstr save_name, u16 host_car, u8 host_seat) const
{
    if (!save_name || !save_name[0]) return;

    string_path sidecar;
    strconcat(sizeof(sidecar), sidecar, save_name, XRR_PEERS_EXT);

    string_path full_path;
    FS.update_path(full_path, "$game_saves$", sidecar);

    if (!has_any_character() && host_seat == 0)
    {
        // A stale sidecar would resurrect a previous session's peers.
        if (FS.exist(full_path))
            FS.file_delete(full_path);
        return;
    }

    IWriter* file = FS.w_open(full_path);
    if (!file)
    {
        Msg("! [xrRazom][PeerDb] Failed to open '%s' for writing", full_path);
        return;
    }

    u32 count = 0;
    for (const auto& kv : m_db)
        if (kv.second.has_character) ++count;

    file->w_u32(XRR_PEERS_MAGIC);
    file->w_u32(XRR_PEERS_VERSION);
    file->w_u32(count);

    for (const auto& kv : m_db)
    {
        const PeerPlayerData& pd = kv.second;
        if (!pd.has_character) continue;

        file->w_stringZ(pd.nickname.c_str());
        file->w_u64(pd.netid);
        file->w_stringZ(pd.faction.c_str());
        file->w_stringZ(pd.visual.c_str());
        file->w_stringZ(pd.armor_section.c_str());
        file->w_stringZ(pd.helmet_section.c_str());
        file->w_stringZ(pd.detector_section.c_str());
        file->w_stringZ(pd.weapon_section.c_str());
        file->w_u8(pd.active_slot);
        file->w_u8(pd.addon_state);
        file->w_stringZ(pd.last_level.c_str());
        file->w_fvector3(pd.last_pos);
        file->w_float(pd.last_yaw);
        file->w_float(pd.last_aim_yaw);
        // Floored only here: live 0 keeps a rejoin dead, but a saved 0 would make
        // load_last_save restore a dead peer into a reload loop.
        file->w_float(_max(pd.health, 0.01f));
        file->w_float(pd.radiation);
        file->w_u32(pd.money);
        for (int i = 0; i < 4; ++i)
            file->w_stringZ(pd.quick_slots[i].c_str());
        file->w_u8(1);

        // Item fields in on-disk order, not write_entry's: a record has no length
        // prefix, so a new field goes last and is version-gated in load().
        file->w_u16(static_cast<u16>(pd.inventory.size()));
        for (const auto& kv : pd.inventory)
        {
            const PeerInventoryItem& item = kv.second;
            file->w_u32(item.peer_item_id);
            file->w_stringZ(item.section.c_str());
            file->w_u16(item.count);
            file->w_float(item.condition);
            file->w_u16(item.ammo_elapsed);
            file->w_u8(item.ammo_type);
            file->w_u8(item.addon_state);
            file->w_u8(item.slot);
            file->w_u8(item.place);
            file->w_u8(item.remaining_uses);
            file->w_u8(item.upgrades.size() < 255 ? static_cast<u8>(item.upgrades.size()) : u8(255));
            for (const auto& upg : item.upgrades)
                file->w_stringZ(upg.c_str());
            file->w_u8(item.se_data_blob.empty() ? u8(0) : u8(1));
            if (!item.se_data_blob.empty())
            {
                file->w_u16(static_cast<u16>(item.se_data_blob.size()));
                file->w(item.se_data_blob.data(), static_cast<u32>(item.se_data_blob.size()));
            }
            file->w_u8(item.gl_grenades);
            file->w_u8(item.scope_index);   // v15
            file->w_u8(item.fire_mode);     // v18
            file->w_u8(item.gl_mode);
            file->w_stringZ(item.scope_section.c_str());   // v20
            file->w_u16(static_cast<u16>(item.instance_record.size()));   // v21
            if (!item.instance_record.empty())
                file->w(item.instance_record.data(), static_cast<u32>(item.instance_record.size()));
        }

        file->w_s32(pd.reputation);
        file->w_s32(pd.rank);
        file->w_u16(static_cast<u16>(pd.relation_community.size()));
        for (const auto& cg : pd.relation_community)
        {
            file->w_u8(cg.community_index);
            file->w_s32(cg.goodwill);
        }
        u16 pers_count = static_cast<u16>(pd.relation_personal.size());
        file->w_u16(pers_count);
        for (const auto& pe : pd.relation_personal)
        {
            file->w_u16(pe.npc_id);
            file->w_s32(pe.goodwill);
        }

        file->w_stringZ(pd.stats_blob.c_str());

        file->w_stringZ(pd.condition_blob.c_str());

        // v10: never folded into `faction`, which stays the true one.
        file->w_stringZ(pd.disguise_faction.c_str());

        // v11
        file->w_u16(static_cast<u16>(pd.vars.size()));
        for (const auto& var : pd.vars)
        {
            file->w_stringZ(var.first.c_str());
            file->w_stringZ(var.second.c_str());
        }

        // v12
        file->w_u16(static_cast<u16>(pd.pstor.size()));
        for (const auto& kv : pd.pstor)
        {
            file->w_stringZ(kv.first.c_str());
            file->w_u16(static_cast<u16>(kv.second.size()));
            if (!kv.second.empty())
                file->w(kv.second.data(), static_cast<u32>(kv.second.size()));
        }
        // v14
        file->w_u16(static_cast<u16>(pd.mdata.size()));
        for (const auto& kv : pd.mdata)
        {
            file->w_stringZ(kv.first.c_str());
            file->w_u16(static_cast<u16>(kv.second.size()));
            if (!kv.second.empty())
                file->w(kv.second.data(), static_cast<u32>(kv.second.size()));
        }
        file->w_u64(pd.mdata_at);

        file->w_u64(pd.last_seen);  // v13
        file->w_u8(pd.lights);  // v17
        file->w_u8(pd.palette_index);  // v19
    }

    if (host_seat > 0)
    {
        file->w_u32(XRR_PEERS_HOST_SEAT_TAG);
        file->w_u16(host_car);
        file->w_u8(host_seat);
    }

    FS.w_close(file);
    Msg("[xrRazom][PeerDb] Saved %u peers to '%s'", count, full_path);
}

// The pre-v14 blob had no per-key cap, and an over-cap entry makes the v14
// loader abandon the rest of the file; drop such entries once, at migration.
static void trim_migrated_mdata(XrrPstorByteMap& map, pcstr nickname)
{
    u32 kept = 0, surplus = 0;
    for (auto it = map.begin(); it != map.end(); )
    {
        if (it->second.size() > XRR_PEER_MDATA_VALUE_MAX || it->first.size() > XRR_PEER_PSTOR_KEY_MAX)
        {
            Msg("! [xrRazom][PeerDb] peer '%s' migration dropped key '%s' (%u B value, %u B key — over cap)",
                nickname, it->first.c_str(), static_cast<u32>(it->second.size()),
                static_cast<u32>(it->first.size()));
            it = map.erase(it);
            continue;
        }
        if (kept == XRR_PEER_PSTOR_COUNT_MAX)
        {
            it = map.erase(it);
            ++surplus;
            continue;
        }
        ++kept;
        ++it;
    }
    if (surplus)
        Msg("! [xrRazom][PeerDb] peer '%s' migration dropped %u key(s) over the %u-entry cap",
            nickname, surplus, XRR_PEER_PSTOR_COUNT_MAX);
}

void XrrPeerDb::load(pcstr save_name)
{
    m_loaded_host_car  = u16(-1);
    m_loaded_host_seat = 0;
    if (!save_name || !save_name[0]) return;

    string_path sidecar;
    strconcat(sizeof(sidecar), sidecar, save_name, XRR_PEERS_EXT);

    string_path full_path;
    FS.update_path(full_path, "$game_saves$", sidecar);

    if (!FS.exist(full_path))
        return;

    IReader* file = FS.r_open(full_path);
    if (!file) return;

    if (file->elapsed() < 12)
    {
        Msg("! [xrRazom][PeerDb] '%s' too small (%d bytes), skipping", full_path, file->length());
        FS.r_close(file);
        return;
    }

    u32 magic = file->r_u32();
    if (magic != XRR_PEERS_MAGIC)
    {
        Msg("! [xrRazom][PeerDb] '%s' bad magic 0x%08X, skipping", full_path, magic);
        FS.r_close(file);
        return;
    }

    u32 version = file->r_u32();
    if (version < XRR_PEERS_VERSION_MIN || version > XRR_PEERS_VERSION)
    {
        Msg("! [xrRazom][PeerDb] '%s' version %u outside [%u..%u], skipping",
            full_path, version, XRR_PEERS_VERSION_MIN, XRR_PEERS_VERSION);
        FS.r_close(file);
        return;
    }
    if (version != XRR_PEERS_VERSION)
        Msg("[xrRazom][PeerDb] '%s' version %u — migrating to %u on next save",
            full_path, version, XRR_PEERS_VERSION);

    u32 count = file->r_u32();
    if (count > 256)
    {
        Msg("! [xrRazom][PeerDb] '%s' peer_count=%u exceeds limit, skipping", full_path, count);
        FS.r_close(file);
        return;
    }

    u32 dropped_untracked = 0;

    for (u32 i = 0; i < count; ++i)
    {
        if (file->eof())
        {
            Msg("! [xrRazom][PeerDb] '%s' truncated at peer %u/%u", full_path, i, count);
            break;
        }

        PeerPlayerData pd;

        file->r_stringZ(pd.nickname);
        pd.netid = file->r_u64();
        file->r_stringZ(pd.faction);
        file->r_stringZ(pd.visual);
        file->r_stringZ(pd.armor_section);
        file->r_stringZ(pd.helmet_section);
        file->r_stringZ(pd.detector_section);
        if (version < 16)
            file->skip_stringZ();
        file->r_stringZ(pd.weapon_section);
        pd.active_slot = file->r_u8();
        pd.addon_state = file->r_u8();
        if (version < 18)
            file->advance(2);     // the active weapon's fire and GL mode, now per item
        file->r_stringZ(pd.last_level);
        file->r_fvector3(pd.last_pos);
        pd.last_yaw     = file->r_float();
        pd.last_aim_yaw = file->r_float();
        pd.health       = file->r_float();
        pd.radiation    = file->r_float();
        pd.money        = file->r_u32();
        for (int slot = 0; slot < 4; ++slot)
            file->r_stringZ(pd.quick_slots[slot]);
        pd.has_character = file->r_u8() != 0;
        pd.connected     = false;
        pd.proxy_host_id = 0;

        u16 inv_count = file->r_u16();
        pd.inventory.reserve(inv_count);
        for (u16 item_index = 0; item_index < inv_count; ++item_index)
        {
            PeerInventoryItem item;
            item.peer_item_id = file->r_u32();
            file->r_stringZ(item.section);
            item.count          = file->r_u16();
            item.condition      = file->r_float();
            item.ammo_elapsed   = file->r_u16();
            item.ammo_type      = file->r_u8();
            item.addon_state    = file->r_u8();
            item.slot           = file->r_u8();
            item.place          = file->r_u8();
            item.remaining_uses = file->r_u8();
            u8 upg_count = file->r_u8();
            for (u8 ui = 0; ui < upg_count; ++ui)
            {
                xr_string upg;
                file->r_stringZ(upg);
                item.upgrades.push_back(std::move(upg));
            }
            if (file->r_u8())
            {
                u16 se_len = file->r_u16();
                item.se_data_blob.resize(se_len);
                if (se_len)
                    file->r(item.se_data_blob.data(), se_len);
            }
            item.gl_grenades = file->r_u8();
            if (version >= 15)
                item.scope_index = file->r_u8();
            if (version >= 18)
            {
                item.fire_mode = file->r_u8();
                item.gl_mode   = file->r_u8();
            }
            // Older records have no section, so their index stands.
            if (version >= 20)
                file->r_stringZ(item.scope_section);
            if (version >= 21)
            {
                const u16 len = file->r_u16();
                item.instance_record.resize(len);
                if (len)
                    file->r(item.instance_record.data(), len);
            }
            // Filtered only after the full read: records carry no length prefix.
            if (xrr_section_is_untracked(item.section.c_str()))
            {
                ++dropped_untracked;
                continue;
            }
            u32 key = item.peer_item_id;
            pd.inventory[key] = std::move(item);
        }

        pd.reputation = file->r_s32();
        pd.rank       = file->r_s32();
        u16 comm_count = file->r_u16();
        pd.relation_community.reserve(comm_count);
        for (u16 ci = 0; ci < comm_count; ++ci)
        {
            PeerCommunityGoodwill cg;
            cg.community_index = file->r_u8();
            cg.goodwill        = file->r_s32();
            pd.relation_community.push_back(cg);
        }

        u16 pers_count = file->r_u16();
        pd.relation_personal.reserve(pers_count);
        for (u16 pi = 0; pi < pers_count; ++pi)
        {
            PeerRelationEntry pe;
            pe.npc_id   = file->r_u16();
            pe.goodwill = file->r_s32();
            pd.relation_personal.push_back(pe);
        }

        file->r_stringZ(pd.stats_blob);

        file->r_stringZ(pd.condition_blob);

        file->r_stringZ(pd.disguise_faction);

        u16 var_count = file->r_u16();
        for (u16 vi = 0; vi < var_count; ++vi)
        {
            xr_string var_key, var_value;
            file->r_stringZ(var_key);
            file->r_stringZ(var_value);
            pd.vars[var_key] = std::move(var_value);
        }

        // save() writes only capped data, so an over-cap length means a corrupt
        // file: stop parsing rather than trust it.
        u16 pstor_count = file->r_u16();
        if (pstor_count > XRR_PEER_PSTOR_COUNT_MAX)
        {
            Msg("! [xrRazom][PeerDb] '%s' pstor_count=%u exceeds cap, skipping rest",
                full_path, pstor_count);
            FS.r_close(file);
            return;
        }
        for (u16 pi = 0; pi < pstor_count; ++pi)
        {
            xr_string pstor_key;
            file->r_stringZ(pstor_key);
            if (pstor_key.size() > XRR_PEER_PSTOR_KEY_MAX)
            {
                Msg("! [xrRazom][PeerDb] '%s' pstor key %u B exceeds cap, skipping rest",
                    full_path, static_cast<u32>(pstor_key.size()));
                FS.r_close(file);
                return;
            }
            u16 len = file->r_u16();
            if (len > XRR_PEER_PSTOR_VALUE_MAX)
            {
                Msg("! [xrRazom][PeerDb] '%s' pstor value %u B exceeds cap, skipping rest",
                    full_path, len);
                FS.r_close(file);
                return;
            }
            xr_vector<u8> bytes(len);
            if (len)
                file->r(bytes.data(), len);
            pd.pstor[std::move(pstor_key)] = std::move(bytes);
        }
        if (version >= 14)
        {
            u16 mdata_count = file->r_u16();
            if (mdata_count > XRR_PEER_PSTOR_COUNT_MAX)
            {
                Msg("! [xrRazom][PeerDb] '%s' mdata_count=%u exceeds cap, skipping rest",
                    full_path, mdata_count);
                FS.r_close(file);
                return;
            }
            for (u16 mi = 0; mi < mdata_count; ++mi)
            {
                xr_string mdata_key;
                file->r_stringZ(mdata_key);
                u16 len = file->r_u16();
                if (mdata_key.size() > XRR_PEER_PSTOR_KEY_MAX || len > XRR_PEER_MDATA_VALUE_MAX)
                {
                    Msg("! [xrRazom][PeerDb] '%s' mdata entry over cap (key %u B, value %u B), "
                        "skipping rest", full_path, static_cast<u32>(mdata_key.size()), len);
                    FS.r_close(file);
                    return;
                }
                xr_vector<u8> bytes(len);
                if (len)
                    file->r(bytes.data(), len);
                pd.mdata[std::move(mdata_key)] = std::move(bytes);
            }
            pd.mdata_at = file->r_u64();
        }
        else
        {
            u32 mdata_len = file->r_u32();
            if (mdata_len > XRR_PEER_PSTOR_TOTAL_MAX)
            {
                Msg("! [xrRazom][PeerDb] '%s' mdata_len=%u exceeds cap, skipping rest",
                    full_path, mdata_len);
                FS.r_close(file);
                return;
            }
            xr_vector<u8> blob(mdata_len);
            if (mdata_len)
            {
                file->r(blob.data(), mdata_len);
                if (xrr_peer_mdata_split_blob(blob, pd.mdata))
                    trim_migrated_mdata(pd.mdata, pd.nickname.c_str());
                else
                {
                    pd.mdata.clear();
                    Msg("! [xrRazom][PeerDb] '%s' pre-v14 mdata blob did not split — peer '%s' "
                        "starts with none", full_path, pd.nickname.c_str());
                }
            }
        }

        // An older record keeps last_seen 0, which sorts it oldest.
        if (version >= 13)
            pd.last_seen = file->r_u64();
        if (version >= 17)
            pd.lights = file->r_u8();
        if (version >= 19)
            pd.palette_index = file->r_u8();

        xr_string key = to_lower(pd.nickname.c_str());
        m_db[key] = std::move(pd);
    }

    if (file->elapsed() >= 7 && file->r_u32() == XRR_PEERS_HOST_SEAT_TAG)
    {
        m_loaded_host_car  = file->r_u16();
        m_loaded_host_seat = file->r_u8();
        Msg("[xrRazom][PeerDb] host saved in car %u, passenger seat %u", u32(m_loaded_host_car),
            u32(m_loaded_host_seat));
    }

    FS.r_close(file);
    Msg("[xrRazom][PeerDb] Loaded %u peers from '%s'", static_cast<u32>(m_db.size()), full_path);
    if (dropped_untracked)
        Msg("[xrRazom][PeerDb] dropped %u untracked (transient or no cform) record(s) on load — "
            "stale phantoms, gone from the next save", dropped_untracked);
}
