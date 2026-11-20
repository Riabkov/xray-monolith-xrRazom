#include "stdafx.h"
#include "pch_script.h"
#include "xrr_artifact_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lifetime.h"
#include "Level.h"
#include "../../xrEngine/xr_object_list.h"
#include "Artefact.h"
#include "PhysicsShellHolder.h"
#include "../../xrphysics/PhysicsShell.h"
#include "../../xrSound/Sound.h"
#include <unordered_set>
#include <unordered_map>

static constexpr u32   POS_TICK_MS        = 200;   // 5 Hz
static constexpr float CORRECT_THRESHOLD  = 0.1f;  // ignore sub-decimetre jitter
static constexpr float SNAP_THRESHOLD     = 0.5f;  // teleport if drift exceeds half a metre
static constexpr float IMPULSE_STRENGTH   = 20.f;  // correction impulse scalar (0.1–0.5 m window)

static constexpr float ART_SENT_DELTA_SQ = 0.05f * 0.05f;  // 5 cm — below the peer's CORRECT_THRESHOLD
static constexpr u32   ART_KEEPALIVE_MS  = 2000;           // refresh vs lost unreliable packets + late arrivals
struct ArtSentState { Fvector pos; u16 vertex; u32 last_ms; };

struct HostArtifactLevelState
{
    u32 pos_accum = 0;
    std::unordered_map<u16, ArtSentState> art_sent;
};
static XrrPerLevel<HostArtifactLevelState> s_host_level;

// Reveal echo suppression
struct RevealEntry { u16 id; u32 expire; };

struct ArtifactLevelState
{
    std::unordered_set<u16> known_artifacts;
    xr_vector<RevealEntry> remote_reveals;
    u32 last_beep_send = 0;
    u32 last_reveal_ping = 0;
};
static XrrPerLevel<ArtifactLevelState> s_level;

void xrr_artifact_register(u16 id)
{
    s_level->known_artifacts.insert(id);
}

void xrr_artifact_unregister(u16 id)
{
    s_level->known_artifacts.erase(id);
    s_host_level->art_sent.erase(id);
}

bool xrr_is_remote_reveal(u16 id)
{
    xr_vector<RevealEntry>& reveals = s_level->remote_reveals;
    const u32 now = Device.dwTimeGlobal;
    for (auto it = reveals.begin(); it != reveals.end(); )
    {
        if (now > it->expire) { it = reveals.erase(it); continue; }
        if (it->id == id) return true;
        ++it;
    }
    return false;
}

static void mark_remote_reveal(u16 id)
{
    for (auto& entry : s_level->remote_reveals)
    {
        if (entry.id == id) { entry.expire = Device.dwTimeGlobal + 6000; return; }
    }
    s_level->remote_reveals.push_back({ id, Device.dwTimeGlobal + 6000 });
}

static constexpr u32 BEEP_MIN_INTERVAL_MS = 100;

// Freed by xrr_artifact_end_level and at shutdown, not declared: a default value leaks the sound.
static ref_sound s_beep_snd;
static bool      s_beep_loaded = false;

static void ensure_beep_sound()
{
    if (s_beep_loaded) return;
    // The af_sound_* beep Anomaly's own detectors play (items_devices.ltx).
    s_beep_snd.create("detectors\\art_beep1", st_Effect, sg_SourceType);
    if (!s_beep_snd._handle())
        Msg("![xrRazom] DETECTOR_BEEP: sound 'detectors\\art_beep1' failed to load — remote beeps will be silent");
    s_beep_loaded = true;
}

// Position sync

void xrr_artifact_pos_host_tick(XrrHost& host, u32 dt_ms)
{
    s_host_level->pos_accum += dt_ms;
    if (s_host_level->pos_accum < POS_TICK_MS) return;
    s_host_level->pos_accum -= POS_TICK_MS;

    if (!g_pGameLevel) return;
    std::unordered_set<u16>& known = s_level->known_artifacts;
    if (known.empty()) return;

    const u32 now = Device.dwTimeGlobal;

    XrrWriter writer;
    writer.w_u8(0);          // count — patched below
    u8 count = 0;

    xr_vector<u16> to_erase;
    for (u16 id : known)
    {
        CObject* obj = Level().Objects.net_Find(id);
        if (!obj) { to_erase.push_back(id); continue; }

        CArtefact* af = smart_cast<CArtefact*>(obj);
        if (!af) { to_erase.push_back(id); continue; }

        if (af->H_Parent()) continue;          // picked up — still tracked
        if (!af->CanBeInvisible()) continue;

        // Off-path: nothing drives the peer's copy, so the prop channel replays it.
        const u16 vertex = af->GetPatrolVertexId();
        if (vertex == u16(-1)) continue;

        const Fvector& pos = af->Position();

        // Vertex too: the peer runs its own FollowByPath and must hear a re-bind
        // even before the artefact has moved.
        ArtSentState& sent = s_host_level->art_sent[id];
        if (sent.last_ms != 0
            && sent.pos.distance_to_sqr(pos) < ART_SENT_DELTA_SQ
            && sent.vertex == vertex
            && now - sent.last_ms < ART_KEEPALIVE_MS)
            continue;
        sent.pos     = pos;
        sent.vertex  = vertex;
        sent.last_ms = now;

        writer.w_u16(id);
        writer.w_vec3(pos);
        writer.w_u16(vertex);

        ++count;
        if (count == 255) break;
    }

    for (u16 id : to_erase)
    {
        known.erase(id);
        s_host_level->art_sent.erase(id);
    }

    if (count == 0) return;

    writer.buf[0] = count;
    host.net.send_rpc_all_unreliable(XrrMsgType::ARTIFACT_POS, writer.buf);
}

static bool is_artifact_id(u32 id)
{
    if (id > 0xFFFF) return false;
    CObject* obj = Level().Objects.net_Find(static_cast<u16>(id));
    return obj && smart_cast<CArtefact*>(obj);
}

void xrr_handle_artifact_pos(XrrReader& rd)
{
    if (!g_pGameLevel) return;

    const u8 count = rd.r_u8();

    for (u8 i = 0; i < count; ++i)
    {
        const u16 id            = rd.r_u16();
        const float tx          = rd.r_f32();
        const float ty          = rd.r_f32();
        const float tz          = rd.r_f32();
        const u16 host_vertex   = rd.r_u16();

        CObject* obj = Level().Objects.net_Find(id);
        if (!obj) continue;

        CArtefact* af = smart_cast<CArtefact*>(obj);
        if (!af) continue;
        if (af->H_Parent()) continue;

        // A parentless artefact can be shell-less while a container move/release
        // is in flight, and ForceTransform derefs the shell with only a debug VERIFY.
        CPhysicsShellHolder* psh = af->cast_physics_shell_holder();
        CPhysicsShell* shell = psh ? psh->PPhysicsShell() : nullptr;
        if (!shell || !shell->isActive()) continue;

        const bool vertex_changed =
            host_vertex != u16(-1) && af->GetPatrolVertexId() != host_vertex;
        if (vertex_changed)
            af->SyncPatrolVertex(host_vertex);

        const Fvector& cur = af->Position();
        const float dx = tx - cur.x;
        const float dy = ty - cur.y;
        const float dz = tz - cur.z;
        const float dist_sq = dx * dx + dy * dy + dz * dz;

        if (dist_sq < CORRECT_THRESHOLD * CORRECT_THRESHOLD && !vertex_changed)
            continue;

        if (vertex_changed || dist_sq > SNAP_THRESHOLD * SNAP_THRESHOLD)
        {
            Fmatrix xform;
            xform.identity();
            xform.translate_over(Fvector().set(tx, ty, tz));
            af->ForceTransform(xform);
            continue;
        }

        const float inv_dist = 1.f / _sqrt(dist_sq);
        Fvector dir;
        dir.set(dx * inv_dist, dy * inv_dist, dz * inv_dist);
        dir.mul(IMPULSE_STRENGTH);
        shell->applyGravityAccel(dir);
    }
}

// Artifact reveal sync

void xrr_on_artifact_revealed(u16 id)
{
    XrrHost* host = xrr_host();
    XrrPeer* peer = host ? nullptr : xrr_peer();
    if (!host && !peer) return;

    if (xrr_is_remote_reveal(id)) return;

    XrrWriter writer;
    writer.w_u32(id);

    if (host)
        host->net.send_rpc_all(XrrMsgType::ARTIFACT_REVEAL, writer.buf);
    else
        peer->net.send_to_host_reliable(XrrMsgType::ARTIFACT_REVEAL, writer.buf);
}

static void reveal_local_artifact(u16 id)
{
    CObject* obj = Level().Objects.net_Find(id);
    if (!obj) return;

    CArtefact* af = smart_cast<CArtefact*>(obj);
    if (!af) return;

    af->SwitchVisibility(true);
}

void xrr_handle_artifact_reveal_up(XrrUp& up)
{
    if (!g_pGameLevel) return;

    const u32 id32 = up.rd.r_u32();
    const u16 id = static_cast<u16>(id32);

    mark_remote_reveal(id);

    // The mark keeps the host's own reveal hook quiet, so the other peers hear of a
    // peer's reveal only from here.
    XrrWriter writer;
    writer.w_u32(id32);
    up.host.net.send_rpc_all_except(up.conn, XrrMsgType::ARTIFACT_REVEAL, writer.buf);

    reveal_local_artifact(id);
}

void xrr_handle_artifact_reveal_down(XrrDown& down)
{
    if (!g_pGameLevel) return;

    const u32 id32 = down.rd.r_u32();

    if (!is_artifact_id(id32)) return;
    const u16 id = static_cast<u16>(id32);

    mark_remote_reveal(id);

    reveal_local_artifact(id);
}

static constexpr u32 REVEAL_PING_MS = 500;

void xrr_reveal_keepalive(u16 id)
{
    XrrHost* host = xrr_host();
    XrrPeer* peer = host ? nullptr : xrr_peer();
    if (!host && !peer) return;

    const u32 now = Device.dwTimeGlobal;
    if (now - s_level->last_reveal_ping < REVEAL_PING_MS) return;
    s_level->last_reveal_ping = now;

    XrrWriter writer;
    writer.w_u32(id);

    if (host)
        host->net.send_rpc_all_unreliable(XrrMsgType::ARTIFACT_REVEAL, writer.buf);
    else
        peer->net.send_to_host_unreliable(XrrMsgType::ARTIFACT_REVEAL, writer.buf);
}

// Detector beep sync

void xrr_on_detector_beep()
{
    XrrHost* host = xrr_host();
    XrrPeer* peer = host ? nullptr : xrr_peer();
    if (!host && !peer) return;

    const u32 now = Device.dwTimeGlobal;
    if (now - s_level->last_beep_send < BEEP_MIN_INTERVAL_MS) return;
    s_level->last_beep_send = now;

    // The receiver plays it at this sender's own proxy, not the first dummy.
    XrrWriter writer;
    writer.w_u64((host ? host->net : peer->net).get_my_snetid());

    if (host)
        host->net.send_rpc_all_unreliable(XrrMsgType::DETECTOR_BEEP, writer.buf);
    else
        peer->net.send_to_host_unreliable(XrrMsgType::DETECTOR_BEEP, writer.buf);
}

static void play_beep_at_avatar(XrrNetManager& net, u64 sender_netid)
{
    const u16 avatar_id = net.dummies().avatar_id(sender_netid);
    if (avatar_id == u16(-1))
    {
        Msg("![xrRazom] DETECTOR_BEEP: no dummy mapping for netid=%llu", sender_netid);
        return;
    }
    CObject* dummy = Level().Objects.net_Find(avatar_id);
    if (!dummy)
    {
        Msg("![xrRazom] DETECTOR_BEEP: dummy %u offline (netid=%llu)", avatar_id, sender_netid);
        return;
    }
    const Fvector proxy_pos = dummy->Position();

    CObject* actor = Level().CurrentEntity();
    if (!actor) return;

    const float dist_sq = actor->Position().distance_to_sqr(proxy_pos);
    if (dist_sq > 30.f * 30.f) return;

    ensure_beep_sound();
    if (s_beep_snd._handle())
        s_beep_snd.play_at_pos(nullptr, proxy_pos, 0);
}

void xrr_handle_detector_beep_up(XrrUp& up)
{
    if (!g_pGameLevel) return;

    const u64 sender_netid = up.rd.r_u64();
    if (!up.rd.good()) return;

    XrrWriter relay;
    relay.w_u64(sender_netid);
    for (const auto& info : up.host.net.get_player_manager()->peers())
    {
        if (info.netid == sender_netid) continue;
        XrrRpcDispatcher::send_unreliable(info.conn, XrrMsgType::DETECTOR_BEEP, relay.buf);
    }

    play_beep_at_avatar(up.host.net, sender_netid);
}

void xrr_handle_detector_beep_down(XrrDown& down)
{
    if (!g_pGameLevel) return;

    const u64 sender_netid = down.rd.r_u64();
    if (!down.rd.good()) return;

    play_beep_at_avatar(down.peer.net, sender_netid);
}

void xrr_write_artifact_path_entry(lua_State* L, int& idx, XrrWriter& writer)
{
    // The table is addressed absolutely so the path value can sit above it
    // until the write; a relative -1 would move under every push.
    const int table = lua_gettop(L);

    XrrArtifactPathWire entry;

    lua_rawgeti(L, table, idx++);
    entry.host_id = static_cast<u32>(lua_tointeger(L, -1));
    lua_pop(L, 1);

    lua_rawgeti(L, table, idx++);
    const char* path = lua_tostring(L, -1);
    entry.path = xrr_str_view(path);

    lua_rawgeti(L, table, idx++);
    entry.waypoint = static_cast<u16>(lua_tointeger(L, -1));
    lua_pop(L, 1);

    lua_rawgeti(L, table, idx++);
    entry.force_xz = static_cast<float>(lua_tonumber(L, -1));
    lua_pop(L, 1);

    lua_rawgeti(L, table, idx++);
    entry.force_y = static_cast<float>(lua_tonumber(L, -1));
    lua_pop(L, 1);

    entry.write(writer);
    lua_pop(L, 1);   // the borrowed path
}

void xrr_artifact_end_level()
{
    xrr_artifact_release_sound();
}

void xrr_artifact_release_sound()
{
    if (!s_beep_loaded) return;
    s_beep_snd.destroy();
    s_beep_loaded = false;
}
