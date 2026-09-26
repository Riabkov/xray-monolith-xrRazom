#include "stdafx.h"
#include "pch_script.h"
#include "xrr_npc_inventory_queue.h"
#include "xrr_mirror_registry.h"
#include "../net/xrr_net_manager.h"
#include "../sync/xrr_trade_sync.h"
#include "Level.h"
#include "../../xrEngine/xr_object_list.h"
#include "InventoryOwner.h"
#include <algorithm>

// How long an applied set still counts as pending while its items come online.
// Must stay below the weapon arm's ACTIVATE_TIMEOUT_MS (6000).
static constexpr u32 SETTLE_MS = 3000u;

void XrrNpcInventoryQueue::queue(u32 host_id,
                                 xr_vector<XrrItemSnapshot> items,
                                 u32 money, xr_string cfg, bool stock)
{
    m_entries.erase(
        std::remove_if(m_entries.begin(), m_entries.end(),
            [host_id](const Entry& e) { return e.host_id == host_id; }),
        m_entries.end());

    Entry e;
    e.host_id = host_id;
    e.items   = std::move(items);
    e.money   = money;
    e.cfg     = std::move(cfg);
    e.stock   = stock;
    m_entries.push_back(std::move(e));
}

bool XrrNpcInventoryQueue::has_pending(u16 id) const
{
    for (const Entry& e : m_entries)
        if (e.host_id == id) return true;
    auto it = m_settling.find(id);
    return it != m_settling.end() && Device.dwTimeGlobal < it->second;
}

void XrrNpcInventoryQueue::clear()
{
    if (!m_entries.empty())
        Msg("![xrRazom][Client] npc inventory queue: %u sets undelivered at teardown",
            static_cast<u32>(m_entries.size()));
    m_entries.clear();
    m_settling.clear();
}

void XrrNpcInventoryQueue::drop(u16 id)
{
    m_entries.erase(
        std::remove_if(m_entries.begin(), m_entries.end(),
            [id](const Entry& e) { return e.host_id == id; }),
        m_entries.end());
    m_settling.erase(id);
}

void XrrNpcInventoryQueue::drain(const MirrorRegistry& mirrors)
{
    if (m_entries.empty()) return;
    if (!g_pGameLevel) return;

    // Each apply spawns the whole inventory; an unthrottled dense join can
    // exhaust the heap mid-spawn.
    static constexpr u32 MAX_APPLIES_PER_FRAME = 2;
    u32 applied = 0;

    auto it = m_entries.begin();
    while (it != m_entries.end())
    {
        const u16 local_id = static_cast<u16>(it->host_id);
        CObject*  obj      = mirrors.resolve_obj(local_id);
        // Static all.spawn traders are never mirror-registered. Id 0 is this
        // peer's own actor, never a snapshot target.
        if (!obj && local_id != 0)
        {
            CObject* o = Level().Objects.net_Find(local_id);
            if (o && smart_cast<CInventoryOwner*>(o))
                obj = o;
        }

        if (obj)
        {
            if (applied >= MAX_APPLIES_PER_FRAME)
            {
                ++it;
                continue;
            }
            xrr_apply_npc_snapshot(local_id, it->host_id, it->items, it->money,
                                   it->cfg.c_str(), it->cfg.size(), it->stock);
            m_settling[local_id] = Device.dwTimeGlobal + SETTLE_MS;
            ++applied;
            it = m_entries.erase(it);
            continue;
        }

        ++it;
    }
}
