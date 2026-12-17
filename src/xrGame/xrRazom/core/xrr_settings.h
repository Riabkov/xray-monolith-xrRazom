#pragma once

// xrRazom's player-facing options. Each is a console variable persisted in
// user.ltx, which execUserScript replays before the device, main menu or Lua VM
// exist; the initialisers in xrr_settings.cpp are the only defaults anywhere.

// A bool option MUST be registered as CCC_Mask: UIOptions sends "on"/"off",
// which CCC_Integer would atoi() to 0.
enum XrrSettingsFlag : u32
{
    XRR_SET_HOST_SESSION         = 1u << 0,   // xrr_host_session
    XRR_SET_HOST_STEAM           = 1u << 1,   // xrr_host_steam
    XRR_SET_FRIENDLY_FIRE        = 1u << 2,   // xrr_friendly_fire
    XRR_SET_ALLOW_PEER_SAVE_LOAD = 1u << 3,   // xrr_allow_peer_save_load
    XRR_SET_SYNC_TELEPORT        = 1u << 4,   // xrr_sync_teleport
    XRR_SET_SHOW_MARKS           = 1u << 5,   // xrr_show_marks
    XRR_SET_SHOW_NAMES           = 1u << 6,   // xrr_show_names
    XRR_SET_SHOW_PLAYERS_HP      = 1u << 7,   // xrr_show_players_hp
    XRR_SET_SHOW_NET_HEALTH      = 1u << 8,   // xrr_show_net_health
    XRR_SET_CHAT_ENABLE          = 1u << 9,   // xrr_chat_enable
    XRR_SET_CHAT_SOUND           = 1u << 10,  // xrr_chat_sound
    XRR_SET_PARTY_FAST_TRAVEL    = 1u << 11,  // xrr_party_fast_travel
    // Unsupported: admits a peer whose merged-config fingerprint differs.
    XRR_SET_SKIP_MOD_CHECK       = 1u << 12,  // xrr_skip_mod_check
    // Off: no wounded state at all, a lethal hit kills.
    XRR_SET_RESCUE               = 1u << 13,  // xrr_rescue
    // Off: a rescue spends no medkit and applies none, even if one is carried.
    XRR_SET_RESCUE_MEDKIT        = 1u << 14,  // xrr_rescue_medkit
    // Console only: the host logs [rel-dbg] goodwill writes and NPC attitudes.
    XRR_SET_DEBUG_RELATIONS      = 1u << 15,  // xrr_debug_relations
    XRR_SET_VOICE_ENABLE         = 1u << 16,  // xrr_voice_enable
    XRR_SET_VOICE_DENOISE        = 1u << 17,  // xrr_voice_denoise
    XRR_SET_VOICE_RADIO          = 1u << 18,  // xrr_voice_radio; a session rule
    XRR_SET_VOICE_INTERFERENCE   = 1u << 19,  // xrr_voice_interference; a session rule
};

enum XrrVoiceMode : u32
{
    XRR_VOICE_MODE_PTT  = 0,   // xrr_voice_mode ptt
    XRR_VOICE_MODE_OPEN = 1,   // xrr_voice_mode open
};

extern Flags32  g_xrr_flags;
extern int      g_xrr_host_lan_port;
extern int      g_xrr_max_players;
extern int      g_xrr_teleport_radius;   // metres; 0 = whole level
extern int      g_xrr_gather_radius;     // metres; group actions need the party this close
extern int      g_xrr_tag_duration;      // seconds
extern int      g_xrr_nameplate_distance; // metres; 0 = unlimited
extern int      g_xrr_ads_overlay_alpha;  // percent, 0..100; pings and nameplates near reticle while ADS
// 64 keeps the 63-char truncation identical to the rename sanitizer's cap and
// to m_nickname_hello[64].
extern string64 g_xrr_player_name;
extern int       g_xrr_voice_volume;   // percent, 0..200
extern int       g_xrr_voice_radio_volume;   // percent, 0..100
extern int       g_xrr_voice_radio_noise;    // percent of the squelch and the baseline hiss, 0..100
extern int       g_xrr_voice_mic_volume;   // percent, 0..300
extern int       g_xrr_voice_range;    // metres; a session rule
extern string256 g_xrr_voice_device;   // "" = the system default capture device
extern u32       g_xrr_voice_mode;     // XrrVoiceMode
extern int       g_xrr_voice_sensitivity;    // the open-mic gate, 0..100; 50 = the default thresholds

inline bool xrr_setting(u32 mask) { return !!g_xrr_flags.test(mask); }

// Called only on an actual change. Both must tolerate a missing XrrNetManager:
// except on a Steam +connect cold start, the user.ltx replay precedes it.
void xrr_settings_on_flag_changed(u32 mask);
void xrr_settings_on_player_name_changed();

// Pushes the values cached elsewhere into their caches: a fresh install has no
// user.ltx line to replay, so the compiled defaults arrive only through this.
void xrr_settings_apply_all();

void xrr_settings_persist_player_name(const char* name);
