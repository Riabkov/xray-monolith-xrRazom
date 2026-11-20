#include "stdafx.h"
#include "pch_script.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lifetime.h"
#include "xrr_net_rpc.h"
#include "xrr_net_manager.h"
#include "xrr_rpc_world.h"
#include "xrr_time_authority.h"
#include "xrr_world_entry.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_emission_wire.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_time_manager.h"
#include "Actor.h"
#include "ActorCondition.h"
#include "Level.h"
#include "CustomMonster.h"
#include "sound_player.h"
#include "script_sound.h"
#include "space_restrictor.h"
#include "ZoneCampfire.h"
#include "../../xrEngine/xr_object_list.h"
#include "game_news.h"
#include "script_engine.h"
#include "../sync/xrr_news_i18n.h"
#include "../sync/xrr_zone_state_sync.h"
#include "../sync/xrr_mcm_sync.h"
#include "../sync/xrr_level_music_sync.h"
#include "../sync/xrr_entity_release.h"
#include "xrServer_Objects_ALife.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "map_manager.h"
#include "../sync/xrr_pda_sync.h"
#include "../player/xrr_player_manager.h"
#include <steam/isteamnetworkingsockets.h>

// Deferred GAME_NEWS broadcast
// Vanilla Lua calls set_sound_play and give_game_news in either order, so the
// broadcast is flushed once per tick with whichever sound arrived. A sound is
// classified like a line, so one set by a local line never pairs with a shared one.

static bool hosting_peers();
static bool news_is_shared();

struct PendingNewsBroadcast {
    // Decompiled at queue time, while the translation journal is fresh.
    xr_vector<XrrNewsPart> caption_parts, text_parts;
    xr_string texture;
    u32 delay, show_time;
    u8  type;
};

struct HostNewsSessionState
{
    xr_vector<PendingNewsBroadcast> pending;
    xr_string pending_sound;
};
static XrrPerSession<HostNewsSessionState> s_host_session;

void xrr_set_news_sound(LPCSTR sound)
{
    if (!hosting_peers() || !news_is_shared()) return;
    s_host_session->pending_sound = sound ? sound : "";
}

static void send_game_news(XrrHost& host,
                           const xr_vector<XrrNewsPart>& caption_parts,
                           const xr_vector<XrrNewsPart>& text_parts,
                           pcstr texture,
                           u32 delay, u32 show_time, u8 type,
                           pcstr sound)
{
    XrrWriter writer;
    XrrNewsI18n::write_parts(writer, caption_parts);
    XrrNewsI18n::write_parts(writer, text_parts);
    writer.w_str(texture);
    writer.w_u32(delay);
    writer.w_u32(show_time);
    writer.w_u8(type);
    writer.w_str(sound ? sound : "");
    host.net.send_rpc_all(XrrMsgType::GAME_NEWS, writer.buf);
}

void xrr_tick_pending_news(XrrHost& host)
{
    HostNewsSessionState& session = *s_host_session;
    if (session.pending.empty()) { session.pending_sound.clear(); return; }

    for (auto& news : session.pending)
    {
        send_game_news(host, news.caption_parts, news.text_parts, news.texture.c_str(),
                       news.delay, news.show_time, news.type, session.pending_sound.c_str());
        session.pending_sound.clear();
    }
    session.pending.clear();
}

// A peer can receive one toggle twice (dispatch relay and this seam);
// xrr_world_apply_campfire is idempotent.
void xrr_on_campfire_toggle(u16 campfire_id, bool turned_on)
{
    XrrHost* host = xrr_host();
    if (!host || !host->net.has_active_peers()) return;

    xrr_world_send_interact(&host->net, campfire_id, /*type=*/0, turned_on);
}

// Depth counts, not bools: a scope wraps arbitrary Lua that may re-enter a
// wrapped news_manager function.
static int s_news_suppress_depth = 0;
static int s_news_share_depth    = 0;

XrrNewsBroadcastSuppress::XrrNewsBroadcastSuppress()  { ++s_news_suppress_depth; }
XrrNewsBroadcastSuppress::~XrrNewsBroadcastSuppress() { --s_news_suppress_depth; }
XrrNewsBroadcastShare::XrrNewsBroadcastShare()        { ++s_news_share_depth; }
XrrNewsBroadcastShare::~XrrNewsBroadcastShare()       { --s_news_share_depth; }

struct NewsOriginFunction
{
    xr_string source;
    int       linedefined;
};
static xr_vector<xr_string>          s_origin_scripts;
static xr_vector<NewsOriginFunction> s_origin_functions;

void xrr_news_share_script(pcstr name)
{
    xr_string lowered = name;
    for (char& character : lowered) character = static_cast<char>(tolower(static_cast<unsigned char>(character)));
    if (std::find(s_origin_scripts.begin(), s_origin_scripts.end(), lowered) == s_origin_scripts.end())
        s_origin_scripts.push_back(std::move(lowered));
}

void xrr_news_share_function(pcstr source, int linedefined)
{
    for (const auto& origin : s_origin_functions)
        if (origin.linedefined == linedefined && origin.source == source) return;
    s_origin_functions.push_back({ source, linedefined });
}

void xrr_news_origins_clear()
{
    s_origin_scripts.clear();
    s_origin_functions.clear();
}

// A chunk is named "@" + the loaded file's path; its script is the basename
// without the extension, matched case-insensitively as namespaces are lowercased.
static bool frame_is_origin(const lua_Debug& ar)
{
    if (!ar.source) return false;
    for (const auto& origin : s_origin_functions)
        if (origin.linedefined == ar.linedefined && origin.source == ar.source) return true;

    if (s_origin_scripts.empty() || ar.source[0] != '@') return false;
    pcstr base = ar.source + 1;
    for (pcstr cursor = base; *cursor; ++cursor)
        if (*cursor == '\\' || *cursor == '/') base = cursor + 1;
    pcstr dot = strchr(base, '.');
    const size_t len = dot ? static_cast<size_t>(dot - base) : xr_strlen(base);
    for (const auto& script : s_origin_scripts)
        if (script.size() == len && !_strnicmp(base, script.c_str(), len)) return true;
    return false;
}

// Frames of a coroutine are not on the main state's stack: its lines stay local.
static bool origin_on_stack()
{
    if (s_origin_scripts.empty() && s_origin_functions.empty()) return false;
    lua_State* L = ai().script_engine().lua();
    if (!L) return false;
    lua_Debug ar;
    for (int level = 0; lua_getstack(L, level, &ar); ++level)
        if (lua_getinfo(L, "S", &ar) && frame_is_origin(ar)) return true;
    return false;
}

static bool news_is_shared()
{
    if (s_news_suppress_depth) return false;
    if (s_news_share_depth)    return true;
    return origin_on_stack();
}

static bool hosting_peers()
{
    XrrHost* host = xrr_host();
    return host && host->net.has_active_peers();
}

bool xrr_news_share_scope_open()
{
    return s_news_share_depth && !s_news_suppress_depth && hosting_peers();
}

void xrr_queue_game_news(LPCSTR caption, LPCSTR text, LPCSTR texture_name,
                         int delay, int show_time, int type)
{
    if (!hosting_peers() || !news_is_shared())
        return;

    PendingNewsBroadcast nb;
    XrrNewsI18n::decompile(caption, nb.caption_parts);
    XrrNewsI18n::decompile(text,    nb.text_parts);
    nb.texture   = texture_name;
    nb.delay     = static_cast<u32>(delay);
    nb.show_time = static_cast<u32>(show_time);
    nb.type      = static_cast<u8>(type);
    s_host_session->pending.push_back(std::move(nb));
}

void xrr_receive_game_news(LPCSTR caption, LPCSTR text, LPCSTR texture_name,
                           int delay, int show_time, int type, LPCSTR sound)
{
    CActor* act = Actor();
    if (!act) return;
    if (!texture_name || !*texture_name) return;

    GAME_NEWS_DATA nd;
    nd.m_type       = static_cast<GAME_NEWS_DATA::eNewsType>(type);
    nd.news_caption = caption;
    nd.news_text    = text;
    nd.texture_name = texture_name;
    if (show_time != 0)
        nd.show_time = show_time;

    if (delay == 0)
        act->AddGameNews(nd);
    else
        act->AddGameNews_deffered(nd, delay);

    if (sound && *sound)
    {
        luabind::functor<void> fn;
        if (ai().script_engine().functor("xr_sound.set_sound_play", fn))
            fn(act->ID(), sound);
    }
}

// World / gameplay message handlers

// type 0 = campfire, 2 = button.
void xrr_world_send_interact(XrrNetManager* mgr, u16 obj_id, u8 type, bool state)
{
    XrrWriter writer;
    writer.w_u32(obj_id);
    writer.w_u8(type);
    writer.w_bool(state);
    mgr->send_up_or_fanout(XrrMsgType::INTERACT, writer.buf);
}

void xrr_world_apply_campfire(u16 obj_id, bool on)
{
    if (!g_pGameLevel) return;
    auto* cf = smart_cast<CZoneCampfire*>(Level().Objects.net_Find(obj_id));
    if (!cf || cf->is_on() == on) return;
    if (on) cf->turn_on_script();
    else    cf->turn_off_script();
}

static void apply_interact(lua_State* L, XrrReader& rd)
{
    u32  obj_id = rd.r_u32();
    u8   kind   = rd.r_u8();
    bool state  = rd.r_bool();

    if (kind == 2)
    {
        lua_pushnumber(L, 0);
        lua_pushnumber(L, obj_id);
        lua_pushboolean(L, state);
        xrr_lua_call_safe(L, "OnPlayerSwitchButton", 3);
    }
    else if (kind == 0)
        xrr_world_apply_campfire(static_cast<u16>(obj_id), state);
}

static void handle_interact(XrrUp& up)
{
    apply_interact(up.L, up.rd);
    up.host.net.relay_raw_reliable_except(up.conn, up.raw);
}

static void handle_interact(XrrDown& down)
{
    apply_interact(down.L, down.rd);
}

void xrr_world_send_use_intent(XrrNetManager* mgr, pcstr verb, u32 obj_id, u8 state, pcstr args)
{
    XrrWriter writer;
    writer.w_str(verb ? verb : "");
    writer.w_u32(obj_id);
    writer.w_u8(state);
    writer.w_str(args ? args : "");
    Msg("[xrRazom][use] → verb=%s obj=%u state=%u", verb ? verb : "", obj_id, state);
    mgr->send_to_host_reliable(XrrMsgType::WORLD_USE_INTENT, writer.buf);
}

static void handle_use_intent(XrrUp& up)
{
    lua_State* L  = up.L;
    XrrReader& rd = up.rd;
    XrrStrView verb   = rd.r_str();
    u32        obj_id = rd.r_u32();
    u8         state  = rd.r_u8();
    XrrStrView args   = rd.r_str();
    if (!rd.good()) return;

    const u64 netid = up.sender;
    Msg("[xrRazom][use] ← verb=%.*s obj=%u from=%llu",
        (int)verb.len, verb.ptr, obj_id, netid);

    lua_pushlstring(L, verb.ptr, verb.len);
    lua_pushnumber(L, obj_id);
    lua_pushnumber(L, state);
    lua_pushlstring(L, args.ptr, args.len);
    xrr_lua_push_u64_str(L, netid);
    xrr_lua_call_safe(L, "OnWorldUseIntent", 5);
}

void xrr_world_send_logic_section(u16 obj_id, pcstr section)
{
    XrrWriter writer;
    writer.w_u32(obj_id);
    writer.w_str(section ? section : "");
    if (XrrHost* host = xrr_host())
        host->net.send_rpc_world(XrrMsgType::LOGIC_SECTION, writer.buf);
    else if (XrrPeer* peer = xrr_peer())
        peer->net.send_to_host_reliable(XrrMsgType::LOGIC_SECTION, writer.buf);
}

static void apply_logic_section(lua_State* L, u32 obj_id, const XrrStrView& section)
{
    lua_pushnumber(L, obj_id);
    lua_pushlstring(L, section.ptr, section.len);
    xrr_lua_call_safe(L, "OnLogicSection", 2);
}

// A restrictor's section is the host's alone to write, so a peer's is neither
// applied nor relayed.
static void handle_logic_section(XrrUp& up)
{
    u32        obj_id  = up.rd.r_u32();
    XrrStrView section = up.rd.r_str();
    if (!up.rd.good()) return;

    if (g_pGameLevel
        && smart_cast<CSpaceRestrictor*>(Level().Objects.net_Find(static_cast<u16>(obj_id))))
        return;

    apply_logic_section(up.L, obj_id, section);
    up.host.net.relay_raw_reliable_except(up.conn, up.raw, XrrReach::World);
}

static void handle_logic_section(XrrDown& down)
{
    u32        obj_id  = down.rd.r_u32();
    XrrStrView section = down.rd.r_str();
    if (!down.rd.good()) return;

    apply_logic_section(down.L, obj_id, section);
}

static void write_restrictor_effect(XrrWriter& writer, u16 restrictor_id, u8 effect, pcstr args)
{
    writer.w_u8(effect);
    writer.w_u16(restrictor_id);
    writer.w_str(args ? args : "");
}

static void host_send_restrictor_effect_to(XrrHost& host, u64 netid, u16 restrictor_id,
                                           u8 effect, pcstr args)
{
    if (!netid) return;
    XrrWriter writer;
    write_restrictor_effect(writer, restrictor_id, effect, args);
    host.net.send_rpc_to(netid, XrrMsgType::RESTRICTOR_EFFECT, writer.buf);
}

void xrr_world_send_restrictor_effect(u16 target_avatar, u16 restrictor_id, u8 effect, pcstr args)
{
    XrrHost* host = xrr_host();
    if (!host) return;
    if (target_avatar != XRR_EVERY_PEER)
    {
        host_send_restrictor_effect_to(*host, host->net.dummies().peer_netid(target_avatar),
                                       restrictor_id, effect, args);
        return;
    }
    XrrWriter writer;
    write_restrictor_effect(writer, restrictor_id, effect, args);
    host->net.send_rpc_all(XrrMsgType::RESTRICTOR_EFFECT, writer.buf);
}

void xrr_world_send_restrictor_effect_to(u64 netid, u16 restrictor_id, u8 effect, pcstr args)
{
    if (XrrHost* host = xrr_host())
        host_send_restrictor_effect_to(*host, netid, restrictor_id, effect, args);
}

static void handle_restrictor_effect(XrrDown& down)
{
    lua_State* L  = down.L;
    XrrReader& rd = down.rd;
    const u8   effect = rd.r_u8();
    const u16  id     = rd.r_u16();
    XrrStrView args   = rd.r_str();
    if (!rd.good()) return;

    lua_pushnumber(L, id);
    lua_pushnumber(L, effect);
    lua_pushlstring(L, args.ptr, args.len);
    xrr_lua_call_safe(L, "OnRestrictorEffect", 3);
}

void xrr_world_send_radio_channel_state(XrrNetManager* mgr, u8 channel, u8 kind, pcstr name)
{
    if (!name || !*name) return;
    XrrWriter writer;
    writer.w_u8(channel);
    writer.w_u8(kind);
    writer.w_str(name);
    mgr->send_rpc_all(XrrMsgType::RADIO_CHANNEL_STATE, writer.buf);
}

static void handle_radio_channel_state(XrrDown& down)
{
    lua_State* L  = down.L;
    XrrReader& rd = down.rd;
    u8         channel = rd.r_u8();
    u8         kind    = rd.r_u8();
    XrrStrView name    = rd.r_str();
    if (!rd.good()) return;

    lua_pushnumber(L, channel);
    lua_pushnumber(L, kind);
    lua_pushlstring(L, name.ptr, name.len);
    xrr_lua_call_safe(L, "OnRadioChannelState", 3);
}

static void handle_sound(XrrDown& down)
{
    XrrReader& rd = down.rd;
    XrrStrView name  = rd.r_str();
    float      x     = rd.r_f32();
    float      y     = rd.r_f32();
    float      z     = rd.r_f32();
    u16        se_id = rd.r_u16();
    u32        synchro_mask = rd.r_u32();
    XrrStrView bone  = rd.r_str();
    if (!rd.good()) return;

    const xr_string file_name(name.ptr, name.len);

    // Through the mirror's own sound player, which is what picks the talking head animation.
    CObject* source = g_pGameLevel ? Level().Objects.net_Find(se_id) : nullptr;
    if (xrr_is_npc_mirror(source))
    {
        if (CCustomMonster* monster = smart_cast<CCustomMonster*>(source))
        {
            const xr_string bone_name(bone.ptr, bone.len);
            if (monster->sound().play_replicated(file_name.c_str(), synchro_mask, bone_name.c_str()))
                return;
        }
    }

    xrr_world_play_sound_at(file_name.c_str(), Fvector().set(x, y, z), se_id);
}

// CScriptSound, not a bare ref_sound: PlayNoFeedback runs the COnBeforePlayScriptSound
// hook mods use to attenuate or veto. The emitter keeps its own copy of the sound data,
// so the sound outlives this function.
void xrr_world_play_sound_at(pcstr file_name, const Fvector& pos, u16 anchor_id)
{
    string_path path;
    if (!file_name || !*file_name || !FS.exist(path, "$game_sounds$", file_name, ".ogg"))
        return;

    // Never the local actor: a sound it owns raises a local AI-hearing event.
    CGameObject* anchor = g_pGameLevel ? smart_cast<CGameObject*>(Level().Objects.net_Find(anchor_id)) : nullptr;
    if (anchor && anchor == Actor())
        anchor = nullptr;

    CScriptSound snd(file_name);
    snd.PlayNoFeedback(anchor ? anchor->lua_game_object() : nullptr, 0, 0.f, pos, 1.f, 1.f);
}

void xrr_world_send_emission_psy(XrrNetManager* mgr, bool is_psy, bool active,
                                 u32 year, u32 month, u32 day, u32 hour, u32 minute, u32 second, u32 delta,
                                 u32 ay, u32 amo, u32 ad, u32 ah, u32 ami, u32 as)
{
    XrrEmissionWire wire;
    wire.is_psy = is_psy;
    wire.active = active;
    wire.inited = { year,  month,  day,  hour,  minute,  second  };
    wire.delta  = delta;
    wire.last   = { ay, amo, ad, ah, ami, as };

    XrrWriter writer;
    wire.write(writer);
    mgr->send_rpc_all(XrrMsgType::EMISSION, writer.buf);
}

// Pushes 15 values.
static void push_emission(lua_State* L, const XrrEmissionWire& wire)
{
    lua_pushboolean(L, wire.is_psy);
    lua_pushboolean(L, wire.active);
    lua_pushnumber(L, wire.inited.year); lua_pushnumber(L, wire.inited.month); lua_pushnumber(L, wire.inited.day);
    lua_pushnumber(L, wire.inited.hour); lua_pushnumber(L, wire.inited.minute); lua_pushnumber(L, wire.inited.second);
    lua_pushnumber(L, wire.delta);
    lua_pushnumber(L, wire.last.year);   lua_pushnumber(L, wire.last.month);   lua_pushnumber(L, wire.last.day);
    lua_pushnumber(L, wire.last.hour);   lua_pushnumber(L, wire.last.minute);   lua_pushnumber(L, wire.last.second);
}

static void handle_emission(XrrDown& down)
{
    XrrEmissionWire wire;
    wire.read(down.rd);

    push_emission(down.L, wire);
    xrr_lua_call_safe(down.L, "OnEmissionPsy", 15);
}

void xrr_world_request_entity_despawn(XrrNetManager* mgr, u16 se_id)
{
    if (mgr->is_host()) return;
    const CSE_Abstract* se = xrr_server_entity(se_id);
    if (!se)
    {
        Msg("![xrRazom] despawn request for id %u not sent: no server entity here", u32(se_id));
        return;
    }
    XrrWriter writer;
    writer.w_u16(se_id);
    writer.w_str(se->s_name.c_str());
    mgr->send_to_host_reliable(XrrMsgType::DESPAWN_REQUEST, writer.buf);
}

// The section fingerprints the id: a stale one must not release the id's successor.
// The actor (id 0) passes that check on every machine, hence its own refusal. A squad
// needs Lua's remove_squad, which xrr_release_entity skips.
static void handle_despawn_request(XrrUp& up)
{
    lua_State* L  = up.L;
    XrrReader& rd = up.rd;
    const u16 server_id = rd.r_u16();
    char section[256];
    xrr_copy_strview(section, rd.r_str());
    if (!rd.good()) return;

    const CSE_Abstract* se = xrr_server_entity(server_id);
    if (!se) return;
    if (xr_strcmp(se->s_name.c_str(), section) != 0)
    {
        Msg("![xrRazom] despawn request refused: id %u is [%s], the peer asked for [%s]",
            u32(server_id), se->s_name.c_str(), section);
        return;
    }
    if (server_id == 0 || smart_cast<const CSE_ALifeCreatureAbstract*>(se)
        || smart_cast<const CSE_ALifeOnlineOfflineGroup*>(se) || xrr_is_player_dummy(server_id))
    {
        Msg("![xrRazom] despawn request refused: id %u [%s] is a creature, a squad or a player",
            u32(server_id), section);
        return;
    }
    // The spot leaves first: its removal seam is what tears the bed down on peers.
    if (XrrPdaSync::is_bed_section(section))
    {
        static const shared_str sleep_spot("ui_pda2_actor_sleep_location");
        Level().MapManager().RemoveMapLocation(sleep_spot, server_id);
        xrr_on_lua_spot_removed(server_id, sleep_spot.c_str());
        lua_pushnumber(L, server_id);
        lua_pushstring(L, section);
        xrr_lua_call_safe(L, "xrr_forget_bed", 2);
    }
    xrr_release_entity(server_id);
}

void xrr_world_send_time_changed(XrrNetManager* mgr)
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    XrrWriter writer;
    writer.w_u64(xrr_game_time_now_ms());
    writer.w_f32(alife->time_manager().time_factor());
    mgr->send_rpc_all(XrrMsgType::TIME_SYNC, writer.buf);
}

static void handle_time_sync(XrrDown& down)
{
    lua_State* L  = down.L;
    XrrReader& rd = down.rd;
    if (rd.end - rd.cursor >= 12)
    {
        u64   host_time_ms  = rd.r_u64();
        float host_tf       = rd.r_f32();
        // Optional trailing flag, present only on the join-phase sync.
        bool  is_join       = (rd.end - rd.cursor >= 1) ? (rd.r_u8() != 0) : false;
        // As of now, not of frame start: the join-bulk frame can last seconds.
        u64   local_time_ms = xrr_game_time_now_ms();

        // The host clock kept running while the message sat in the inbound queue.
        // Transit is not measured, so the peer can land slightly behind, never ahead.
        const u32 queue_wait_ms = xrr_msg_queue_wait_ms();
        const u64 host_now_ms   = host_time_ms +
            static_cast<u64>(double(host_tf) * double(queue_wait_ms));

        const s64 delta_ms = static_cast<s64>(host_now_ms) - static_cast<s64>(local_time_ms);
        // Applied here, not in Lua: level.change_game_time cannot carry seconds.
        if (delta_ms > 0)
            xrr_apply_clock_delta_ms(static_cast<u64>(delta_ms));
        Msg("[xrRazom][time] TIME_SYNC %+.3f game-sec (queue wait %u ms, tf=%.1f, join=%d)",
            double(delta_ms) / 1000.0, queue_wait_ms, host_tf, int(is_join));

        lua_pushnumber(L, static_cast<lua_Number>(delta_ms) / 1000.0);
        lua_pushnumber(L, host_tf);
        {
            XrrTimeSyncApplyGuard guard;  // lets OnTimeChanged's set_time_factor pass the chokepoint
            xrr_lua_call_safe(L, "OnTimeChanged", 2);
        }

        // Otherwise the join's clock jump lands as one giant condition step
        // (starvation). After a sleep that drain is vanilla, so join only.
        if (is_join)
        {
            if (CActor* actor = Actor())
                actor->conditions().XrrResetConditionTimeBaseline();
        }
    }
    else
    {
        xrr_lua_call_safe(L, "OnTimeChanged", 0);
    }
}

void xrr_world_send_time_advance_request(XrrPeer& peer, u16 minutes, u8 reason)
{
    XrrWriter writer;
    writer.w_u16(minutes);
    writer.w_u8(reason);
    peer.net.send_to_host_reliable(XrrMsgType::TIME_ADVANCE_REQUEST, writer.buf);
}

static void handle_time_advance_request(XrrUp& up)
{
    lua_State* L  = up.L;
    XrrReader& rd = up.rd;
    const u16 minutes = rd.r_u16();
    const u8  reason  = rd.r_u8();
    if (!rd.good()) return;

    if (!xrr_time_advance_host_apply(u32(up.conn), minutes, reason))
        return;

    lua_pushinteger(L, minutes);
    lua_pushinteger(L, reason);
    xrr_lua_call_safe(L, "OnTimeAdvanced", 2);
}

static void send_weather_sync(XrrNetManager* mgr, bool changed, pcstr name)
{
    XrrWriter writer;
    writer.w_bool(changed);
    writer.w_str(name ? name : "");
    mgr->send_rpc_all(XrrMsgType::WEATHER_SYNC, writer.buf);
}

// Not GetWeather(): that names the FX while one plays, and a peer starts any FX
// name it receives here.
void xrr_world_send_weather_changed(XrrNetManager* mgr, bool changed)
{
    send_weather_sync(mgr, changed, g_pGamePersistent->Environment().CurrentCycleName.c_str());
}

void xrr_on_weather_fx_started(pcstr name)
{
    XrrHost* host = xrr_host();
    if (host && host->net.has_active_peers())
        send_weather_sync(&host->net, true, name);
}

static void handle_weather_sync(XrrDown& down)
{
    lua_State* L  = down.L;
    XrrReader& rd = down.rd;
    bool changed = rd.r_bool();
    if (rd.end - rd.cursor < 2)
    {
        lua_pushboolean(L, changed);
        xrr_lua_call_safe(L, "OnWeatherChanged", 1);
        return;
    }
    XrrStrView name = rd.r_str();
    if (name.len)
    {
        CEnvironment& env = g_pGamePersistent->Environment();
        const shared_str s_name(xr_string(name.ptr, name.len).c_str());
        // SetWeatherFX R_ASSERTs an unknown name, and FX files are outside the config
        // fingerprint. Its false while an FX plays dedups the peer's own emission FX.
        if (env.WeatherFXs.find(s_name) != env.WeatherFXs.end())
        {
            if (env.CurrentWeather && env.Current[0] && env.Current[1])
                env.SetWeatherFX(s_name);
            else
                Msg("![xrRazom][weather] FX '%s' arrived before the environment is up — dropped", s_name.c_str());
            return;
        }
        if (env.WeatherCycles.find(s_name) == env.WeatherCycles.end())
        {
            Msg("![xrRazom][weather] '%s' is neither a weather cycle nor an FX here — dropped", s_name.c_str());
            return;
        }
    }
    const auto to_shared = [](const XrrStrView& view) { return shared_str(xr_string(view.ptr, view.len).c_str()); };
    if (name.len && rd.cursor < rd.end)
    {
        CEnvironment& env = g_pGamePersistent->Environment();
        const auto tail = XrrWeatherJoinTail(rd.r_u8());
        if (tail == XrrWeatherJoinTail::Fx)
        {
            const shared_str fx = to_shared(rd.r_str());
            const float remaining = rd.r_f32();
            if (rd.good() && remaining > 0.f && env.WeatherFXs.find(fx) != env.WeatherFXs.end())
            {
                // The forced cycle drops any FX of our own and is what the FX hands back to.
                env.SetWeather(to_shared(name), true);
                env.StartWeatherFXFromTime(fx, remaining);
                return;
            }
            Msg("![xrRazom][weather] join FX '%s' unusable here — cycle only", fx.c_str());
        }
        else if (tail == XrrWeatherJoinTail::Blend)
        {
            // The host's in-progress blend, applied over the snapped cycle.
            XrrStrView from = rd.r_str();
            XrrStrView to = rd.r_str();
            const float weight = rd.r_f32();
            auto is_cycle = [&](const XrrStrView& view)
            {
                return env.WeatherCycles.find(to_shared(view)) != env.WeatherCycles.end();
            };
            if (rd.good() && is_cycle(from) && is_cycle(to))
            {
                lua_pushboolean(L, changed);
                lua_pushlstring(L, name.ptr, name.len);
                lua_pushlstring(L, from.ptr, from.len);
                lua_pushlstring(L, to.ptr, to.len);
                lua_pushnumber(L, weight);
                xrr_lua_call_safe(L, "OnWeatherChanged", 5);
                return;
            }
            Msg("![xrRazom][weather] join blend '%.*s'->'%.*s' unusable here — cycle only",
                int(from.len), from.ptr, int(to.len), to.ptr);
        }
    }
    lua_pushboolean(L, changed);
    lua_pushlstring(L, name.ptr, name.len);
    xrr_lua_call_safe(L, "OnWeatherChanged", 2);
}

// The netid names the receiver: this peer, by construction.
static void handle_emission_sync_with(XrrDown& down)
{
    down.rd.r_u64();
    handle_emission(down);
}

static void handle_game_news(XrrDown& down)
{
    XrrReader& rd = down.rd;
    xr_vector<XrrNewsPart> caption_parts, text_parts;
    if (!XrrNewsI18n::read_parts(rd, caption_parts)) return;
    if (!XrrNewsI18n::read_parts(rd, text_parts))    return;
    XrrStrView texture   = rd.r_str();
    u32        delay     = rd.r_u32();
    u32        show_time = rd.r_u32();
    u8         type      = rd.r_u8();
    XrrStrView sound     = rd.r_str();
    if (!rd.good()) return;

    // Rebuilt in this machine's locale; unmatched parts carry the host's text.
    const xr_string s_caption = XrrNewsI18n::rebuild(caption_parts);
    const xr_string s_text    = XrrNewsI18n::rebuild(text_parts);
    xr_string s_texture(texture.ptr, texture.len);
    xr_string s_sound  (sound.ptr,   sound.len);

    xrr_receive_game_news(s_caption.c_str(), s_text.c_str(), s_texture.c_str(),
                          static_cast<int>(delay), static_cast<int>(show_time),
                          static_cast<int>(type), s_sound.c_str());
}

void xrr_world_send_effector(u8 kind, pcstr name, u16 id, u8 loop, float param)
{
    XrrHost* host = xrr_host();
    if (!host) return;
    XrrWriter writer;
    writer.w_u8(kind);
    writer.w_str(name ? name : "");
    writer.w_u16(id);
    writer.w_u8(loop);
    writer.w_f32(param);
    host->net.send_rpc_all(XrrMsgType::WORLD_EFFECTOR, writer.buf);
}

static void handle_world_effector(XrrDown& down)
{
    lua_State* L  = down.L;
    XrrReader& rd = down.rd;
    u8         kind  = rd.r_u8();
    XrrStrView name  = rd.r_str();
    u16        id    = rd.r_u16();
    u8         loop  = rd.r_u8();
    float      param = rd.r_f32();
    if (!rd.good()) return;

    lua_pushnumber(L, kind);
    lua_pushlstring(L, name.ptr, name.len);
    lua_pushnumber(L, id);
    lua_pushnumber(L, loop);
    lua_pushnumber(L, param);
    xrr_lua_call_safe(L, "OnWorldEffector", 5);
}

void xrr_world_send_peer_screen_msg(XrrHost& host, u64 target_netid, u8 kind, pcstr arg)
{
    XrrWriter writer;
    writer.w_u8(kind);
    writer.w_str(arg ? arg : "");
    host.net.send_rpc_to(target_netid, XrrMsgType::PEER_SCREEN_MSG, writer.buf);
}

static void handle_peer_screen_msg(XrrDown& down)
{
    lua_State* L = down.L;
    const u8 kind = down.rd.r_u8();
    XrrStrView arg = down.rd.r_str();
    if (!L) return;
    lua_pushnumber(L, kind);
    lua_pushlstring(L, arg.ptr, arg.len);
    xrr_lua_call_safe(L, "OnPeerScreenMsg", 2);
}

// SCRIPT_EVENT: xrRazom never reads name or args. An oversized event is refused,
// never truncated.
static const size_t XRR_EVT_NAME_MAX = 64;
static const size_t XRR_EVT_ARGS_MAX = 4096;

// Not send_rpc_to: a joining peer has no world to run a handler in.
static bool send_to_ready_peer(XrrNetManager* mgr, u64 target, const xr_vector<u8>& buf)
{
    XrrPlayerManager* pm = mgr->get_player_manager();
    for (const auto& info : pm->peers())
    {
        if (info.netid != target) continue;
        if (info.conn == k_HSteamNetConnection_Invalid || !pm->is_ready(info.netid)) return false;
        mgr->send_rpc_to_conn(info.conn, XrrMsgType::SCRIPT_EVENT, buf);
        return true;
    }
    return false;
}

static bool host_send_script_event(XrrHost& host, u8 scope, u64 target, pcstr name,
                                   const xr_vector<u8>& buf)
{
    switch (scope)
    {
    case 0:
        host.net.route_any_to_any(XrrMsgType::SCRIPT_EVENT, buf);
        return true;
    case 1:
        Msg("![xrRazom][evt] refused: host cannot send to itself (%s)", name);
        return false;
    case 2:
        if (!send_to_ready_peer(&host.net, target, buf))
        {
            Msg("![xrRazom][evt] refused: peer %llu is not connected or not ready (%s)", target, name);
            return false;
        }
        return true;
    default:
        Msg("![xrRazom][evt] refused: bad scope %u (%s)", scope, name);
        return false;
    }
}

static bool peer_send_script_event(XrrPeer& peer, u8 scope, pcstr name, const xr_vector<u8>& buf)
{
    switch (scope)
    {
    case 0:
        peer.net.route_any_to_any(XrrMsgType::SCRIPT_EVENT, buf);
        return true;
    case 1:
    case 2:
        peer.net.send_to_host_reliable(XrrMsgType::SCRIPT_EVENT, buf);
        return true;
    default:
        Msg("![xrRazom][evt] refused: bad scope %u (%s)", scope, name);
        return false;
    }
}

bool xrr_script_event_send(u8 scope, u64 target, pcstr name, pcstr args)
{
    XrrHost* host = xrr_host();
    XrrPeer* peer = host ? nullptr : xrr_peer();
    if (!host && !peer) return false;

    const size_t name_len = name ? strlen(name) : 0;
    const size_t args_len = args ? strlen(args) : 0;
    if (name_len == 0 || name_len > XRR_EVT_NAME_MAX || args_len > XRR_EVT_ARGS_MAX)
    {
        Msg("![xrRazom][evt] refused: name=%u args=%u bytes", (u32)name_len, (u32)args_len);
        return false;
    }

    XrrWriter writer;
    writer.w_u8(scope);
    writer.w_u64(scope == 2 ? target : 0);
    writer.w_u64(0);  // sender: the host stamps it
    writer.w_str(name);
    writer.w_str(args ? args : "");

    return host ? host_send_script_event(*host, scope, target, name, writer.buf)
                : peer_send_script_event(*peer, scope, name, writer.buf);
}

static void dispatch_script_event(lua_State* L, const XrrStrView& name,
                                  const XrrStrView& args, u64 sender)
{
    if (!L) return;
    lua_pushlstring(L, name.ptr, name.len);
    lua_pushlstring(L, args.ptr, args.len);
    if (sender == 0) lua_pushstring(L, "host");
    else             xrr_lua_push_u64_str(L, sender);
    xrr_lua_call_safe(L, "OnScriptEvent", 3);
}

static void handle_script_event(XrrDown& down)
{
    XrrReader& rd = down.rd;
    rd.r_u8();
    rd.r_u64();
    const u64  wire_sender = rd.r_u64();  // the host stamped it
    XrrStrView name        = rd.r_str();
    XrrStrView args        = rd.r_str();
    if (!rd.good()) return;

    dispatch_script_event(down.L, name, args, wire_sender);
}

static void handle_script_event(XrrUp& up)
{
    lua_State* L  = up.L;
    XrrReader& rd = up.rd;
    const u8   scope       = rd.r_u8();
    const u64  target      = rd.r_u64();
    rd.r_u64();  // the wire sender: never trusted here, the host stamps it
    XrrStrView name        = rd.r_str();
    XrrStrView args        = rd.r_str();
    if (!rd.good()) return;

    XrrNetManager* const mgr = &up.host.net;
    const u64 from = up.sender;
    // The sender's client is not trusted to have enforced the caps.
    if (name.len == 0 || name.len > XRR_EVT_NAME_MAX || args.len > XRR_EVT_ARGS_MAX)
    {
        Msg("![xrRazom][evt] dropped: peer %llu sent name=%u args=%u bytes", from, (u32)name.len, (u32)args.len);
        return;
    }

    // Re-serialized with the stamped sender; the inbound packet is never forwarded.
    XrrWriter writer;
    writer.w_u8(scope);
    writer.w_u64(target);
    writer.w_u64(from);
    writer.w_u16(name.len); writer.w_raw(name.ptr, name.len);
    writer.w_u16(args.len); writer.w_raw(args.ptr, args.len);

    switch (scope)
    {
    case 0:
        dispatch_script_event(L, name, args, from);
        mgr->route_any_to_any(XrrMsgType::SCRIPT_EVENT, writer.buf, up.conn);
        return;
    case 1:
        dispatch_script_event(L, name, args, from);
        return;
    case 2:
        if (target == from)
        {
            Msg("![xrRazom][evt] dropped: peer %llu addressed itself", from);
            return;
        }
        if (!send_to_ready_peer(mgr, target, writer.buf))
            Msg("![xrRazom][evt] dropped: target %llu is not connected or not ready", target);
        return;
    default:
        Msg("![xrRazom][evt] dropped: bad scope %u", scope);
        return;
    }
}

void xrr_world_send_anomaly_zones_sync()
{
    XrrHost* host = xrr_host();
    if (!host || host->net.get_player_manager()->peers().empty()) return;
    lua_State* const L = host->net.lua_state();
    if (!L) return;

    if (!xrr_lua_collect_table(L, "xrr_collect_anomaly_zone_states",
                               "xrr_world_send_anomaly_zones_sync: xrr_collect_anomaly_zone_states()"))
        return;

    int idx = 1;

    lua_rawgeti(L, -1, idx++);
    const u16 zone_count = static_cast<u16>(lua_tointeger(L, -1));
    lua_pop(L, 1);

    XrrWriter writer;
    writer.w_u16(zone_count);

    for (u16 i = 0; i < zone_count; ++i)
    {
        lua_rawgeti(L, -1, idx++);
        writer.w_u16(static_cast<u16>(lua_tointeger(L, -1)));
        lua_pop(L, 1);

        lua_rawgeti(L, -1, idx++);
        writer.w_u8(static_cast<u8>(lua_tointeger(L, -1)));
        lua_pop(L, 1);
    }

    lua_pop(L, 1);  // result table

    host->net.send_rpc_world(XrrMsgType::ANOMALY_ZONES_SYNC, writer.buf);
    Msg("[xrRazom] AnomalyZonesSync broadcast: %d zones", zone_count);
}

static void handle_anomaly_zones_sync(XrrDown& down)
{
    lua_State* L  = down.L;
    XrrReader& rd = down.rd;
    const u16 zone_count = rd.r_u16();
    for (u16 i = 0; i < zone_count; ++i)
    {
        const u16 zone_id  = rd.r_u16();
        const u8  layer    = rd.r_u8();
        if (!rd.good()) break;

        lua_pushnumber(L, zone_id);
        lua_pushnumber(L, layer);
        xrr_lua_call_safe(L, "OnAnomalyZoneLayer", 2);
    }
}

// Pulse anomaly

void xrr_world_send_pulse_anomaly(XrrNetManager* mgr, pcstr level, float x, float y, float z,
                                  HSteamNetConnection originator)
{
    if (!level || !*level) return;
    XrrWriter writer;
    writer.w_str(level);
    writer.w_f32(x);
    writer.w_f32(y);
    writer.w_f32(z);
    mgr->route_any_to_any(XrrMsgType::PULSE_ANOMALY, writer.buf, originator);
}

struct PulseStrike
{
    XrrStrView level;
    float x, y, z;
};

static bool replay_pulse_anomaly(lua_State* L, XrrReader& rd, PulseStrike& strike)
{
    strike.level = rd.r_str();
    strike.x = rd.r_f32();
    strike.y = rd.r_f32();
    strike.z = rd.r_f32();
    if (!rd.good()) return false;

    lua_pushlstring(L, strike.level.ptr, strike.level.len);
    lua_pushnumber(L, strike.x);
    lua_pushnumber(L, strike.y);
    lua_pushnumber(L, strike.z);
    xrr_lua_call_safe(L, "OnPulseAnomaly", 4);
    return true;
}

static void handle_pulse_anomaly(XrrUp& up)
{
    PulseStrike strike;
    if (!replay_pulse_anomaly(up.L, up.rd, strike)) return;

    xr_string lvl(strike.level.ptr, strike.level.len);
    xrr_world_send_pulse_anomaly(&up.host.net, lvl.c_str(), strike.x, strike.y, strike.z, up.conn);
}

static void handle_pulse_anomaly(XrrDown& down)
{
    PulseStrike strike;
    replay_pulse_anomaly(down.L, down.rd, strike);
}

// Mines sync

void xrr_world_send_mine_plant(pcstr section, u8 mode, u8 delay,
                               float x, float y, float z, u32 lvid, u16 gvid)
{
    XrrPeer* peer = xrr_peer();
    if (!peer) return;
    XrrWriter writer;
    writer.w_str(section ? section : "");
    writer.w_u8(mode);
    writer.w_u8(delay);
    writer.w_f32(x); writer.w_f32(y); writer.w_f32(z);
    writer.w_u32(lvid);
    writer.w_u16(gvid);
    peer->net.send_to_host_reliable(XrrMsgType::PEER_MINE_PLANT, writer.buf);
}

static void handle_peer_mine_plant(XrrUp& up)
{
    lua_State* L  = up.L;
    XrrReader& rd = up.rd;
    XrrStrView section = rd.r_str();
    u8         mode    = rd.r_u8();
    u8         delay   = rd.r_u8();
    float      x       = rd.r_f32();
    float      y       = rd.r_f32();
    float      z       = rd.r_f32();
    u32        lvid    = rd.r_u32();
    u16        gvid    = rd.r_u16();
    lua_pushlstring(L, section.ptr, section.len);
    lua_pushnumber(L, mode);
    lua_pushnumber(L, delay);
    lua_pushnumber(L, x);
    lua_pushnumber(L, y);
    lua_pushnumber(L, z);
    lua_pushnumber(L, lvid);
    lua_pushnumber(L, gvid);
    xrr_lua_call_safe(L, "OnPeerMinePlant", 8);
}

// reason 0 = host ended/quit, 1 = host loaded a save without this peer.
// Teardown is scheduled, not inline: the rest of this dispatch batch still runs.
static void handle_session_reset(XrrDown& down)
{
    lua_State* L = down.L;
    const u8 reason = down.rd.r_u8();
    Msg("[xrRazom] SESSION_RESET received — reason=%u", reason);

    down.peer.net.end_level("level transition");
    xrr_world_entry().enter(xrr_world_entry().booting() ? XrrEntryPhase::Resetting
                            : down.peer.net.is_game_loaded() ? XrrEntryPhase::LiveUnjoined
                                                          : XrrEntryPhase::Idle, "SESSION_RESET");

    if (L)
    {
        lua_pushnumber(L, reason);
        xrr_lua_call_safe(L, "OnSessionReset", 1);
    }

    down.peer.net.request_session_reset();
}

// Dispatcher

bool xrr_dispatch_world_up(XrrMsgType type, XrrUp& up)
{
    switch (type)
    {
    case XrrMsgType::INTERACT:             handle_interact(up); return true;
    case XrrMsgType::LOGIC_SECTION:        handle_logic_section(up); return true;
    case XrrMsgType::WORLD_USE_INTENT:     handle_use_intent(up); return true;
    case XrrMsgType::DESPAWN_REQUEST:      handle_despawn_request(up); return true;
    case XrrMsgType::TIME_ADVANCE_REQUEST: handle_time_advance_request(up); return true;
    case XrrMsgType::SCRIPT_EVENT:         handle_script_event(up); return true;
    case XrrMsgType::PULSE_ANOMALY:        handle_pulse_anomaly(up); return true;
    case XrrMsgType::PEER_MINE_PLANT:      handle_peer_mine_plant(up); return true;
    default:
        return false;
    }
}

bool xrr_dispatch_world_down(XrrMsgType type, XrrDown& down)
{
    switch (type)
    {
    case XrrMsgType::INTERACT:            handle_interact(down); return true;
    case XrrMsgType::LOGIC_SECTION:       handle_logic_section(down); return true;
    case XrrMsgType::RESTRICTOR_EFFECT:   handle_restrictor_effect(down); return true;
    case XrrMsgType::SOUND:               handle_sound(down); return true;
    case XrrMsgType::RADIO_CHANNEL_STATE: handle_radio_channel_state(down); return true;
    case XrrMsgType::EMISSION:            handle_emission(down); return true;
    case XrrMsgType::TIME_SYNC:           handle_time_sync(down); return true;
    case XrrMsgType::WEATHER_SYNC:        handle_weather_sync(down); return true;
    case XrrMsgType::EMISSION_SYNC_WITH:  handle_emission_sync_with(down); return true;
    case XrrMsgType::GAME_NEWS:           handle_game_news(down); return true;
    case XrrMsgType::WORLD_EFFECTOR:      handle_world_effector(down); return true;
    case XrrMsgType::LEVEL_MUSIC:         xrr_handle_level_music(down); return true;
    case XrrMsgType::PEER_SCREEN_MSG:     handle_peer_screen_msg(down); return true;
    case XrrMsgType::SCRIPT_EVENT:        handle_script_event(down); return true;
    case XrrMsgType::ANOMALY_ZONES_SYNC:  handle_anomaly_zones_sync(down); return true;
    case XrrMsgType::ZONE_STATE:          XrrZoneStateSync::handle(down.rd); return true;
    case XrrMsgType::MCM_AUTHORITY:       XrrMcmSync::handle(down.L, down.rd); return true;
    case XrrMsgType::PULSE_ANOMALY:       handle_pulse_anomaly(down); return true;
    case XrrMsgType::SESSION_RESET:       handle_session_reset(down); return true;
    default:
        return false;
    }
}
