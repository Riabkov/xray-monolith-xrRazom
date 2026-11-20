#include "stdafx.h"
#include "pch_script.h"
#include "xrr_item_facts.h"
#include "xrr_item_facts_host.h"
#include "xrr_item_facts_peer.h"
#include "xrr_item_se_data.h"
#include "xrr_entity_release.h"     // xrr_server_entity
#include "../core/xrr_engine_bridge.h"  // xrr_is_player_dummy
#include "../core/xrr_buf.h"
#include "../net/xrr_net_rpc.h"         // XrrIntentContKind
#include "../core/xrr_lua_call.h"
#include "ai_space.h"
#include "script_engine.h"
#include "Level.h"
#include "InventoryBox.h"
#include "Inventory_item.h"
#include "entity_alive.h"
#include "GameObject.h"
#include "PhysicsShellHolder.h"
#include "xrServer_Objects_ALife_Items.h"
#include "xrServer_Objects_ALife_Monsters.h"

XrrHolder xrr_classify_holder(u16 id)
{
    XrrHolder holder;
    if (id == u16(-1) || !g_pGameLevel) return holder;

    holder.live = smart_cast<CGameObject*>(xrr_live_object(id));
    holder.se   = smart_cast<CSE_ALifeDynamicObject*>(xrr_server_entity(id));

    CObject* me = Level().CurrentEntity();
    if (xrr_is_player_dummy(id) || (me && me->ID() == id))
    {
        holder.cls = XrrHolderClass::Player;
        return holder;
    }
    if (holder.live)
    {
        if (smart_cast<CInventoryBox*>(holder.live))
            holder.cls = XrrHolderClass::Box;
        else if (CEntityAlive* ea = smart_cast<CEntityAlive*>(holder.live))
            holder.cls = ea->g_Alive() ? XrrHolderClass::LiveNpc : XrrHolderClass::Corpse;
        return holder;
    }
    if (holder.se)
    {
        if (smart_cast<CSE_ALifeInventoryBox*>(holder.se))
            holder.cls = XrrHolderClass::Box;
        else if (CSE_ALifeCreatureAbstract* ca = smart_cast<CSE_ALifeCreatureAbstract*>(holder.se))
            holder.cls = ca->get_health() <= 0.f ? XrrHolderClass::Corpse : XrrHolderClass::LiveNpc;
        // A static trader is no creature on the server side.
        else if (smart_cast<CSE_ALifeTrader*>(holder.se))
            holder.cls = XrrHolderClass::LiveNpc;
    }
    return holder;
}

XrrIntentContKind xrr_container_kind(CObject* obj)
{
    if (smart_cast<CInventoryBox*>(obj))
        return XRR_CONT_BOX;
    CEntityAlive* ea = smart_cast<CEntityAlive*>(obj);
    if (ea && !ea->g_Alive())
        return XRR_CONT_CORPSE;
    return XRR_CONT_NONE;
}

CPhysicsShell* xrr_item_shell(CGameObject* go)
{
    CPhysicsShellHolder* psh = go ? go->cast_physics_shell_holder() : nullptr;
    return psh ? psh->PPhysicsShell() : nullptr;
}

void XrrItemPlacement::write(XrrWriter& writer) const
{
    writer.w_vec3(pos);
    writer.w_vec3(angle);
    writer.w_u8(fixed ? 1u : 0u);
    writer.w_u32(lvid);
    writer.w_u16(gvid);
}

void XrrItemPlacement::read(XrrReader& rd)
{
    pos     = rd.r_vec3();
    angle   = rd.r_vec3();
    fixed   = rd.r_u8() != 0;
    lvid    = rd.r_u32();
    gvid    = rd.r_u16();
}

float xrr_item_condition_of_se(CSE_Abstract* se, bool* from_table)
{
    if (from_table) *from_table = false;
    CSE_ALifeInventoryItem* ii = se->cast_inventory_item();
    if (!ii) return 1.f;
    if (CInventoryItem* itm = smart_cast<CInventoryItem*>(xrr_live_object(se->ID)))
        return itm->GetCondition();

    // Weapons, outfits and helmets refresh the CSE through their UPDATE packet. A
    // peer's CSE is host-fed; its own table is a local cache. bind_item keeps uses,
    // not condition, for a multi-use item.
    if (xrr_is_peer_session()
        || se->cast_item_weapon() || smart_cast<CSE_ALifeItemCustomOutfit*>(se)
        || smart_cast<CSE_ALifeItemHelmet*>(se)
        || !READ_IF_EXISTS(pSettings, r_bool, se->s_name, "use_condition", FALSE)
        || READ_IF_EXISTS(pSettings, r_u8, se->s_name, "max_uses", 1) >= 2)
        return ii->m_fCondition;

    lua_State* L = ai().script_engine().lua();
    lua_getglobal(L, "xrr_item_saved_condition");
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return ii->m_fCondition; }
    lua_pushnumber(L, se->ID);
    if (!xrr_lua_pcall(L, 1, 1, "xrr_item_saved_condition")) return ii->m_fCondition;
    const bool found = lua_isnumber(L, -1) != 0;
    const float condition = found ? static_cast<float>(lua_tonumber(L, -1)) : ii->m_fCondition;
    lua_pop(L, 1);
    if (from_table) *from_table = found;
    return condition;
}

XrrItemSnapshot xrr_item_snapshot_of_se(CSE_Abstract* se, bool with_se_data)
{
    CObject* obj = g_pGameLevel ? Level().Objects.net_Find(se->ID) : nullptr;
    CInventoryItem* itm = (obj && !obj->getDestroy()) ? smart_cast<CInventoryItem*>(obj) : nullptr;
    if (itm)
        return XrrItemSnapshot::from_item(itm, with_se_data);

    XrrItemSnapshot snapshot;
    snapshot.item_id = static_cast<u16>(se->ID);
    snapshot.section = se->s_name.c_str();
    if (CSE_ALifeInventoryItem* ii = se->cast_inventory_item())
    {
        snapshot.condition = xrr_item_condition_of_se(se);
        snapshot.upgrades.reserve(ii->m_upgrades.size());
        for (const shared_str& upg : ii->m_upgrades)
            snapshot.upgrades.emplace_back(upg.c_str());
    }
    if (CSE_ALifeItemWeapon* wpn = smart_cast<CSE_ALifeItemWeapon*>(se))
    {
        snapshot.ammo_elapsed = wpn->a_elapsed;
        snapshot.ammo_type    = wpn->ammo_type;
        snapshot.addon_state  = static_cast<u8>(wpn->m_addon_flags.get());
        snapshot.scope_index  = wpn->m_cur_scope;
        snapshot.gl_grenades  = wpn->a_elapsed_grenades.pack_to_byte();
    }
    else if (CSE_ALifeItemAmmo* am = smart_cast<CSE_ALifeItemAmmo*>(se))
    {
        snapshot.ammo_count = am->a_elapsed;
    }
    if (with_se_data)
        snapshot.se_data_blob = xrr_capture_item_se_blob(static_cast<u16>(se->ID));
    return snapshot;
}

void xrr_item_facts_end_level(const char* reason)
{
    xrr_item_facts_host_end_level(reason);
    xrr_item_facts_peer_end_level(reason);
}
