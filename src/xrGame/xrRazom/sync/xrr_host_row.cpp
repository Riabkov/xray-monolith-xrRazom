#include "stdafx.h"
#include "xrr_host_row.h"
#include "xrr_creation_rows.h"
#include "xrr_entity_release.h"
#include "xrr_item_se_data.h"
#include "xrr_item_snapshot.h"
#include "xrr_mirror_map.h"
#include "Level.h"
#include "xrServer.h"
#include "xrMessages.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "alife_story_registry.h"
#include "xrServer_Objects_ALife.h"
#include "xrServer_Objects_ALife_Items.h"
#include "Weapon.h"

namespace
{
    struct RowHeader { string128 section; u16 id = u16(-1); u16 parent = u16(-1); };

    // Spawn_Read rewinds the spawn packet itself; the header is read only to look.
    bool load_row(const XrrHostRow& row, NET_Packet& spawn, NET_Packet& update, RowHeader& header)
    {
        if (!row.spawn.len || row.spawn.len > sizeof(spawn.B.data) || row.update.len > sizeof(update.B.data))
            return false;
        spawn.B.count = row.spawn.len;
        std::memcpy(spawn.B.data, row.spawn.ptr, row.spawn.len);
        update.B.count = row.update.len;
        std::memcpy(update.B.data, row.update.ptr, row.update.len);

        u16 type;
        spawn.r_begin(type);
        if (type != M_SPAWN) return false;
        spawn.r_stringZ(header.section);
        string256 name_replace;
        spawn.r_stringZ(name_replace);
        u8 ignored_byte;
        spawn.r_u8(ignored_byte);
        spawn.r_u8(ignored_byte);
        Fvector ignored_vec;
        spawn.r_vec3(ignored_vec);
        spawn.r_vec3(ignored_vec);
        u16 respawn;
        spawn.r_u16(respawn);
        spawn.r_u16(header.id);
        spawn.r_u16(header.parent);

        update.r_begin(type);
        return type == M_UPDATE;
    }
}

static constexpr pcstr CLAIM_WAITS = "the id is still being freed";

bool xrr_host_row_write_flags(XrrWriter& writer, u8 flags, CSE_Abstract* se)
{
    const CSE_ALifeItemWeapon* record = se ? se->cast_item_weapon() : nullptr;
    // The live list, as snapshots name it: the ini may have been rewritten since its Load.
    const CWeapon* live = record ? smart_cast<CWeapon*>(xrr_live_object(u16(se->ID))) : nullptr;
    const xr_string section = live ? xrr_scope_section(live) : record ? xrr_scope_section(record) : xr_string();
    if (section.empty())
    {
        writer.w_u8(flags);
        return flags != 0;
    }
    writer.w_u8(u8(flags | XRR_ROW_SCOPE));
    xrr_write_scope_section(writer, section);
    return true;
}

bool xrr_host_row_read_flags(XrrReader& rd, u8& flags, xr_string& scope_section)
{
    flags = rd.r_u8();
    scope_section.clear();
    if (flags & XRR_ROW_SCOPE)
        xrr_read_scope_section(rd, scope_section);
    flags &= u8(~XRR_ROW_SCOPE);
    return rd.good();
}

bool xrr_host_row_read(XrrReader& rd, XrrHostRow& row)
{
    row.id     = rd.r_u16();
    row.spawn  = rd.r_str_raw(rd.r_u16());
    row.update = rd.r_str_raw(rd.r_u16());
    if (!xrr_read_se_blob_field(rd, row.blob)) return false;
    return xrr_host_row_read_flags(rd, row.flags, row.scope_section);
}

CSE_ALifeDynamicObject* xrr_host_row_create(const XrrHostRow& row)
{
    NET_Packet spawn, update;
    RowHeader header;
    if (!load_row(row, spawn, update, header)) return nullptr;
    CSE_Abstract* se = F_entity_Create(header.section);
    auto* dyn = smart_cast<CSE_ALifeDynamicObject*>(se);
    if (!dyn)
    {
        if (se) F_entity_Destroy(se);
        return nullptr;
    }
    dyn->Spawn_Read(spawn);
    dyn->UPDATE_Read(update);
    return dyn;
}

bool xrr_host_row_read_in_place(const XrrHostRow& row, CSE_ALifeDynamicObject* se)
{
    NET_Packet spawn, update;
    RowHeader header;
    if (!load_row(row, spawn, update, header) || xr_strcmp(header.section, se->s_name.c_str())
        || header.id != se->ID || header.parent != se->ID_Parent)
        return false;
    const ALife::_STORY_ID story = se->m_story_id;
    const GameGraph::_GRAPH_ID graph = se->m_tGraphID;
    se->Spawn_Read(spawn);
    se->UPDATE_Read(update);
    se->m_story_id = story;
    se->m_tGraphID = graph;
    return true;
}

void xrr_host_row_discard(CSE_ALifeDynamicObject* se)
{
    CSE_Abstract* abs = se;
    F_entity_Destroy(abs);
}

void xrr_host_row_store_blob(u16 id, const xr_vector<u8>& blob)
{
    if (blob.empty()) return;
    XrrReader br(blob.data(), blob.size());
    xrr_read_item_se_data(br, id);
}

bool xrr_host_row_claim_waits(pcstr why)
{
    return why == CLAIM_WAITS;
}

pcstr xrr_host_row_claim_id(CALifeSimulator* alife, CSE_ALifeDynamicObject* obj, bool spawns_online)
{
    const u16 id = static_cast<u16>(obj->ID);
    switch (xrr_claim_host_id(id, obj->s_name.c_str(), "host row", spawns_online))
    {
    case XrrIdClaim::Wait:    return CLAIM_WAITS;
    case XrrIdClaim::Refused: return "the id stays taken here";
    case XrrIdClaim::Claimed: break;
    }

    const CALifeSimulator* ca = alife;
    if (obj->m_story_id != INVALID_STORY_ID && ca->story_objects().object(obj->m_story_id, true))
    {
        Msg("![xrRazom][rows] row id=%u sec=%s: story id %u already held here — registered without it",
            u32(id), obj->s_name.c_str(), u32(obj->m_story_id));
        obj->m_story_id = INVALID_STORY_ID;
    }
    return nullptr;
}

void xrr_host_row_register(CALifeSimulator* alife, CSE_ALifeDynamicObject* obj)
{
    Level().Server->PerformIDgen(static_cast<u16>(obj->ID));
    alife->register_object(obj, true);
    obj->m_bALifeControl = true;
}
