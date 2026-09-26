#include "stdafx.h"
#include "pch_script.h"
#include "xrr_mirror_map.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"
#include "Level.h"
#include "xrServer.h"
#include "xrr_entity_release.h"
#include "../core/xrr_id_space.h"
#include "../core/xrr_engine_bridge.h"
#include "../../xrEngine/xr_object_list.h"

// Detects an adopt landing on an id this peer released during this world entry.
namespace {
    struct DiagReleased { u32 when_ms; bool was_online; };
    xr_map<u16, DiagReleased> s_diag_released;

    // Bulk releases (container surplus, NPC-inventory clear) would otherwise
    // flood the log and stall the peer.
    constexpr u32 ADOPT_OVER_RELEASED_MAX_LINES = 4;
    u32 s_aor_logged = 0;
    u32 s_aor_total  = 0;
}

void xrr_diag_note_released_id(u16 id, bool was_online)
{
    s_diag_released[id] = { Device.dwTimeGlobal, was_online };
}

void xrr_diag_clear_released_ids()
{
    if (s_aor_total)
        Msg("[xrRazom][diag] ADOPT-OVER-RELEASED census: %u adoption(s) landed on an id this "
            "peer had released, across %u tracked releases this world entry",
            s_aor_total, static_cast<u32>(s_diag_released.size()));
    s_diag_released.clear();
    s_aor_logged = 0;
    s_aor_total  = 0;
}

// A burst of adopt fallbacks means host and peer worlds diverged, which
// otherwise looks like a healthy session with every identity degraded.
namespace
{
    u32  s_fallbacks_this_entry = 0;
    bool s_divergence_warned    = false;
    constexpr u32 FALLBACK_ALARM_AT = 32;
}

void xrr_adopt_fallback_new_entry()
{
    if (s_fallbacks_this_entry)
        Msg("[xrRazom][idspace] adopt fallbacks last world entry: %u",
            s_fallbacks_this_entry);
    s_fallbacks_this_entry = 0;
    s_divergence_warned    = false;
}

static void note_adopt_fallback()
{
    if (++s_fallbacks_this_entry < FALLBACK_ALARM_AT || s_divergence_warned)
        return;
    s_divergence_warned = true;
    Msg("![xrRazom][idspace] WORLD-BUILD DIVERGENT: %u shared-identity refusals "
        "this world entry — host and peer worlds do not line up (mod or "
        "all.spawn mismatch, or an allocation-order change)",
        s_fallbacks_this_entry);
}

u16 xrr_adopt_host_id(u32 host_id, const char* what)
{
    if (!xrr_is_peer_session())      return u16(-1);
    if (host_id >= u32(u16(-1)))     return u16(-1);
    xrServer* srv = g_pGameLevel ? Level().Server : nullptr;
    if (!srv)                        return u16(-1);
    if (!srv->xrr_id_is_free(static_cast<u16>(host_id)))
    {
        note_adopt_fallback();
        // Loud: the only trace of the identity-less mint. Not the alife registry:
        // a non-alife occupant (NPC bolt) would read as "reserved, NO entity".
        CSE_Abstract* occ = xrr_server_entity(static_cast<u16>(host_id));
        if (occ)
            Msg("![xrRazom][idspace] host_id=%u taken locally (%s) — occupant %s spawn_id=%d parent=%u — minting identity-less",
                host_id, what ? what : "?", occ->s_name.c_str(),
                occ->m_tSpawnID == ALife::_SPAWN_ID(-1) ? -1 : int(occ->m_tSpawnID),
                u32(occ->ID_Parent));
        else
            // IN LEASE POOL: the host leased this id to us, yet a channel still names it.
            Msg("![xrRazom][idspace] host_id=%u taken locally (%s) — reserved, NO entity (%s) — minting identity-less",
                host_id, what ? what : "?",
                xrr::idspace::peer_pool_holds(static_cast<u16>(host_id))
                    ? "IN LEASE POOL" : "not pool — mid-destroy?");
        return u16(-1);
    }

    // Adopting an id released moments ago is a crash class; reported, not refused.
    {
        auto it = s_diag_released.find(static_cast<u16>(host_id));
        if (it != s_diag_released.end())
        {
            ++s_aor_total;
            if (s_aor_logged < ADOPT_OVER_RELEASED_MAX_LINES)
            {
                ++s_aor_logged;
                Msg("![xrRazom][diag] ADOPT-OVER-RELEASED id=%u (%s) — released %u ms ago, "
                    "was_online=%d (#%u this world entry)", host_id, what ? what : "?",
                    Device.dwTimeGlobal - it->second.when_ms,
                    it->second.was_online ? 1 : 0, s_aor_total);
            }
            else if (s_aor_logged == ADOPT_OVER_RELEASED_MAX_LINES)
            {
                ++s_aor_logged;   // print the cap notice exactly once
                Msg("![xrRazom][diag] ADOPT-OVER-RELEASED: capped at %u lines this world entry — "
                    "the rest are counted only (census on clear)",
                    ADOPT_OVER_RELEASED_MAX_LINES);
            }
        }
    }

    // An ONLINE release frees the id but only queues the old CObject's GE_DESTROY;
    // left exportable, it would be read as the adopted class (Process_update
    // size-mismatch fatal).
    xrr_destroy_client_object(static_cast<u16>(host_id));

    return static_cast<u16>(host_id);
}

CObject* xrr_resolve_host_id(u16 host_id)
{
    if (!g_pGameLevel) return nullptr;
    return Level().Objects.net_Find(host_id);
}
