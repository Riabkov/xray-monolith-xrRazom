#pragma once

// Thin bridge between vanilla engine code and xrRazom networking.
// Engine files include only this header — they see no xrRazom internals.

// Call from TransferInfo's synchronous apply, not from the GE_INFO_TRANSFER replay.
void xrr_on_actor_info_portion(const char* info_id);

void xrr_on_actor_info_portion_disabled(const char* info_id);

// Use these instead of Local()/Remote(): those gate dormant vanilla MP paths.
bool xrr_is_mirror_npc(u16 id);

// Subset of xrr_is_mirror_npc: only remote players' avatars.
bool xrr_is_player_dummy(u16 id);

// Stays true after the mirror dies: "does xrRazom own this entity's contents".
bool xrr_is_mirror_or_corpse(u16 id);

// Call after the engine's own positional step, for a player-dummy avatar only.
class CGameObject;
void xrr_on_avatar_footstep(CGameObject* avatar, pcstr material, float power);

// xrr_is_mirror_or_corpse plus a rate-limited log line for the refused write.
bool xrr_script_health_write_refused(u16 id);

// True on the frame xrRazom released this id online and the next: the SE is gone
// but the CObject is not, so id-keyed script mdata reads nil in that window.
bool xrr_release_in_flight(u16 id);

// Call at the end of CLevel::remove_objects, after every CObject is destroyed:
// the mirror predicates must keep gating UpdateCL until then.
void xrr_on_level_objects_removed();

// Only for GetGoodwill's missing from→to entry. Fills `goodwill` rebased so the
// proxy's attitude total equals the actor's. False outside a session.
bool xrr_proxy_goodwill_fallback(u16 from, u16 to, int& goodwill);

// Log-only; pass the value about to be stored.
void xrr_debug_goodwill_write(u16 from, u16 to, int goodwill, const char* src);

// Call AFTER the write: `value` is the stored value from Set, the requested delta
// from Change.
void xrr_on_community_goodwill_written(int community, u16 to, int value, bool is_delta);

// Held across ChangeCommunityGoodwill's inner Set, so that Set does not report
// itself as an absolute write.
void xrr_change_goodwill_enter();
void xrr_change_goodwill_leave();
struct XrrCommunityGoodwillChangeScope
{
    XrrCommunityGoodwillChangeScope()  { xrr_change_goodwill_enter(); }
    ~XrrCommunityGoodwillChangeScope() { xrr_change_goodwill_leave(); }
    XrrCommunityGoodwillChangeScope(const XrrCommunityGoodwillChangeScope&) = delete;
    XrrCommunityGoodwillChangeScope& operator=(const XrrCommunityGoodwillChangeScope&) = delete;
};

// Community-goodwill writes toward the actor inside this scope are the acting
// player's own and are not shared with the other players. Nests.
void xrr_own_goodwill_enter();
void xrr_own_goodwill_leave();
struct XrrOwnGoodwillScope
{
    XrrOwnGoodwillScope()  { xrr_own_goodwill_enter(); }
    ~XrrOwnGoodwillScope() { xrr_own_goodwill_leave(); }
    XrrOwnGoodwillScope(const XrrOwnGoodwillScope&) = delete;
    XrrOwnGoodwillScope& operator=(const XrrOwnGoodwillScope&) = delete;
};

// Pass the value about to be stored.
void xrr_on_community_relation_set(int from, int to, int goodwill);

// Call after the swap is applied.
void xrr_on_npc_community_change(u16 npc_id, pcstr bare_community);

// A dead mirror: no longer xrr_is_mirror_npc, still xrRazom-owned.
bool xrr_is_mirror_corpse(u16 id);

class CPhysicsShellHolder;
// True = the grab was relayed to the host; the caller must skip its local capture.
bool xrr_corpse_drag_capture(CPhysicsShellHolder* obj, u16 element);

// Call on any release/use-press; true = a relayed drag was released.
bool xrr_corpse_drag_release();

class CGameObject;

bool xrr_relay_mirror_npc_use(CGameObject* target);

bool xrr_arena_walkin_active();

// Read on the host only: the host's value alone decides whether PvP damage lands.
bool xrr_friendly_fire();

// A torch xrRazom attached to a player proxy; Lua strip/release paths must spare it.
bool xrr_is_mirror_torch_item(u16 id);

// grenade_id is the host's m_fake_missile id (the flying CGrenade), which peers adopt.
void xrr_send_grenade_throw(u32 thrower_id, u32 grenade_id, pcstr section);

struct SHit;
class CGameObject;
// For a mirror NPC or mirror corpse; the caller then returns without its own hit body.
void xrr_on_mirror_hit(CGameObject* victim, const SHit& hit);

// Call before the invulnerability gate: the proxy stays immune, the peer takes the hit.
void xrr_relay_npc_hit_to_peer(u16 target_local_id, const SHit& hit);

void xrr_send_peer_actor_hit(u16 target_client_id, const SHit& hit);

// grenade_id is the local m_fake_missile id.
void xrr_send_player_grenade_throw(pcstr section, u32 grenade_id,
                                   float ox, float oy, float oz,
                                   float vx, float vy, float vz);

void xrr_on_missile_destroy(u16 local_id);

void xrr_on_vampire_start(u16 target_id, u16 source_id);
void xrr_on_vampire_end(u16 target_id, u16 source_id);

// factor is 0..1; proxy_host_id is the receiving peer's avatar.
void xrr_send_polter_detection(u16 source_host_id, u16 proxy_host_id, float factor);

class CEntityAlive;
// nullptr when no proxy is in range or no session.
CEntityAlive* xrr_find_nearest_proxy(const Fvector& pos, float max_dist);

// Returns the count written (≤ cap); 0 in solo.
u32 xrr_player_dummy_ids(u16* out, u32 cap);

// Peer: for a mirror destroyed locally without a host round-trip (psy-dog phantoms).
void xrr_mirror_forget(u16 local_id);

// Host: for a GE_DESTROY outside the alife-release seam (objects with no CSE).
void xrr_send_entity_released(u16 host_id);

// -1.f when there is nothing to add (peer, solo, peerless host). Cheap per call.
float xrr_nearest_peer_dist_sq(const Fvector& pos);

// Returns host_actor_dist unchanged with no session.
float xrr_nearest_actor_distance(const Fvector& obj_pos, float host_actor_dist);

// Host only. For a CWeapon pass the OWNER's id.
bool xrr_peer_wants_crow_id(u16 id);

// Rebuild right after refresh_sched_peer_views; clear whenever the views are cleared.
void xrr_crow_set_rebuild();
void xrr_crow_set_clear();

void xrr_stat_sched_bubble_hit();

#include "xrr_settings.h"

extern int g_xrr_rpc_stats;

extern int g_xrr_pstor_dump_dropped;

// Dev-only.
void xrr_spike_move(const char* args);

// "xrr_net_sim <lag_ms> [loss_pct] [reorder_pct] [reorder_ms]"; empty prints, "off" clears.
void xrr_net_sim_cmd(const char* args);

extern int g_xrr_perf_probe;
// 0 = relative threshold only.
extern int g_xrr_perf_stutter_ms;

extern int g_xrr_player_sync_ms;

// fwd is unit-length in XZ, zero when facing is unknown. Mirrors XrrNetManager::PeerView.
struct XrrPeerAnchor { Fvector pos; Fvector fwd; bool scoped; };

// Host-only, 0 elsewhere. For engine passes centred on the host camera alone —
// CalculateBonesThread would otherwise give an NPC near a remote peer no bone updates.
u32 xrr_peer_anchors(XrrPeerAnchor* out, u32 max_count);

// True on a connected peer: the caller must suppress its local health/break/fuse
// logic, whether or not the hit was forwarded.
bool xrr_send_peer_destroyable_hit(u16 target_id, const SHit& hit);

// Call on the fatal alive→dead transition only.
void xrr_on_destroyable_destroyed(u16 object_id, const Fvector& hit_dir);

void xrr_on_explosive_exploded(u16 object_id, u16 initiator_id,
                               const Fvector& pos, const Fvector& normal);

// Defined in the engine .cpp files that see the full types. True = right type, done.
class CObject;
bool xrr_is_explosive_item(CObject* obj);
bool xrr_force_destroy_object(CObject* obj, const Fvector& hit_dir);
bool xrr_force_break_object(CObject* obj);
bool xrr_force_explode_object(CObject* obj, u16 initiator_id,
                              const Fvector& pos, const Fvector& normal);
bool xrr_hide_explosive_object(CObject* obj);
bool xrr_force_kill_lamp(CObject* obj);

// True while the peer replays a host explosion: CExplosive must skip fragment
// hits and the blast wave, the host already applied the damage.
bool xrr_is_peer_explosion();

// Artifact / detector sync

void xrr_artifact_register(u16 local_id);
void xrr_artifact_unregister(u16 local_id);

// Call keepalive every tick the local detector keeps the artifact in range.
void xrr_on_artifact_revealed(u16 local_id);
void xrr_reveal_keepalive(u16 local_id);

// A remote player's detector pins it revealed: suppress the local auto-hide.
bool xrr_is_remote_reveal(u16 local_id);

void xrr_on_detector_beep();

class CInventoryItem;

void xrr_on_actor_item_take(CInventoryItem* item);

// Physical drops only, not pre-destroy removals (consumed items, quest removals).
void xrr_on_actor_item_drop(CInventoryItem* item);

// Call right after the eUseObject callback, for the local actor only.
void xrr_on_actor_item_use(pcstr section);

// Anomaly never raises GE_ADDON_CHANGE in SP; the real attach path is
// xrr_on_weapon_addon_attached.
void xrr_on_weapon_addon_change(u16 weapon_id, u8 new_state);

// Call after the bitfield is set and the consumed addon is destroyed.
void xrr_on_weapon_addon_attached(u16 weapon_id, u8 new_addon_state,
                                   u16 consumed_item_id);

// Call after the bit is cleared, before the base class spawns the addon back.
void xrr_on_weapon_addon_detached(u16 weapon_id, u8 new_addon_state);

// Fresh installs only (loading == false): a load-time install must not echo.
void xrr_on_item_upgrade_installed(u16 item_id);

// Call after every m_iRemainingUses change, engine and script paths alike.
void xrr_on_remaining_uses_changed(u16 item_id, u8 new_uses);

// discrete = a script set_condition jump; false = per-shot / per-hit wear.
void xrr_on_item_condition_set(u16 item_id, float new_condition, bool discrete);

// Call for every alife object about to be released: alife_release bypasses
// CActor::OnItemDrop.
void xrr_on_alife_actor_item_release(u16 item_id, u16 parent_id);

// The true teardown seam, not the offline switch. Takes the CSE so the creature
// test works while the entity is offline.
class CSE_Abstract;
void xrr_on_alife_entity_release(CSE_Abstract* se);

// box_id == 0: no ammo box was consumed.
void xrr_on_weapon_reload(u16 weapon_id, u16 new_ammo_elapsed, u8 ammo_type,
                          u16 box_id, u16 box_count);

// Call after the underbarrel round is consumed: GL fire bypasses ReloadMagazine.
void xrr_on_gl_grenade_change(u16 weapon_id);

// Call after m_ItemCurrPlace is updated.
void xrr_on_actor_item_place_changed(CInventoryItem* item);

class CGameObject;

// Call once per shell emitted: the only source of mirror fire.
void xrr_on_weapon_shot(CGameObject* parent);

// Local player's own active item only, after the caller's allowlist gate. The
// sender's own OnStateSwitch still runs from vanilla's self-echo.
void xrr_send_local_weapon_state_edge(u8 S, u8 sub_state, u8 ammo_type,
                                      u8 ammo_elapsed, u8 set_next);

// sub_state marking a CMissile edge: CMissile and CWeapon state values collide
// numerically (eThrowStart==eFire, eThrow==eReload). Reload substates never reach 0xFF.
constexpr u8 XRR_WSE_SUB_MISSILE = 0xFF;

void xrr_on_object_net_spawn(CGameObject* obj);

void xrr_on_box_item_added(u16 box_id, u16 item_id);

// Call after a successful GE_OWNERSHIP_TAKE / GE_TRADE_BUY.
void xrr_on_npc_item_added(u16 npc_id, u16 item_id);

// Call from both mint seams (Process_spawn online, spawn_item offline) with the
// parent the entity was created INTO.
void xrr_on_item_created_in_parent(u16 item_id, u16 parent_id);

void xrr_on_weapon_magazine_unloaded(CGameObject* wpn);

// killer may be null.
void xrr_on_entity_die(CGameObject* victim, CGameObject* killer);

// Crows are CEntity, not CEntityAlive, so they need their own seam.
void xrr_on_crow_die(CGameObject* crow);

// Call after the sound name is resolved and the bone position computed.
void xrr_on_npc_sound_play(pcstr sound_name, float x, float y, float z, u16 object_id);

void xrr_on_campfire_toggle(u16 campfire_id, bool turned_on);

// True on a connected peer: the zone must not GENERATE GE_ZONE_STATE_CHANGE, but
// its machine keeps running (OnServer() is true on both machines here).
bool xrr_zone_state_is_remote();

// Call after m_eZoneState is assigned and after the event queue drain, so the
// broadcast order is the applied order.
void xrr_on_zone_state_switch(CGameObject* zone, u8 old_state, u8 new_state);

// `taken` fires BEFORE Process_event_ownership writes the new parent. `destroy`
// takes the pre-destroy parent: ID_Parent already reads 0xffff by then.
void xrr_on_world_item_reject (u16 item_id, u16 parent_id);
void xrr_on_world_item_taken  (u16 item_id, u16 new_parent);
void xrr_on_world_item_offline(u16 item_id);
void xrr_on_world_item_destroy(u16 item_id, u16 parent_at_destroy);

class CPhysicsShell;
void xrr_on_item_shell_frozen(CPhysicsShell* shell, bool frozen);

// Call each beside the matching item hook above; the item hooks do not chain here.
void xrr_on_world_object_offline(u16 object_id);
void xrr_on_world_object_destroy(u16 object_id);
void xrr_note_avatar_item_reject(u16 item_id, u16 parent_id);

// The a-life offline switch for creatures; items use xrr_on_world_item_offline.
void xrr_on_alife_npc_offline(u16 id);

// AI helicopter sync
class CHelicopter;
struct SHit;

void xrr_on_heli_spawn(CHelicopter* heli);

void xrr_on_heli_destroy(u16 id);

bool xrr_is_mirror_heli(u16 id);

// False until a snapshot has arrived; the caller then keeps the last XFORM.
bool xrr_heli_get_mirror_state(u16 id, Fmatrix& out_xform,
                               bool& out_has_enemy, Fvector& out_enemy_pos,
                               bool& out_flaming);

// 0 = none, 1 = death, 2 = explode. Clears on read.
u8 xrr_heli_consume_lifecycle(u16 id);

// Only the local actor's hits are forwarded; the caller drops the rest.
void xrr_send_peer_heli_hit(u16 id, const SHit& hit);

void xrr_on_heli_death(CHelicopter* heli, const Fvector& lin_vel, const Fvector& ang_vel);
void xrr_on_heli_explode(CHelicopter* heli);

// Mounted gun sync: every online car that has a weapon, in every role.
void xrr_on_car_weapon_spawn(u16 id);
void xrr_on_car_weapon_destroy(u16 id);

class CHolderCustom;
bool xrr_local_actor_mans(CHolderCustom* holder);

// Display only; never gates compatibility.
pcstr xrr_mod_version();

// Also true when no session is active.
bool xrr_is_host();

// A host's session stays active while peerless; this needs a connected peer.
bool xrr_has_active_peers();

struct lua_State;

// Call once per frame.
void xrr_tick(lua_State* L);

// From CMainMenu::OnFrame while no level is ready; must not depend on Lua.
void xrr_menu_tick();

// Local player actor only.
void xrr_on_local_actor_net_spawned();

void xrr_script_register(lua_State* L);

// Call before the vanilla transition; true = the caller must abort it (the host
// answers with LOAD_LEVEL).
bool xrr_intercept_level_change(u16 gvid, u32 lvid,
                                const Fvector& pos, const Fvector& angles);

class CSE_ALifeCreatureActor;
// Call from CALifeGraphRegistry::update() as the actor CSE first registers, before
// setup_current_level() reads its vertex. True if it relocated the actor.
bool xrr_relocate_join_actor(CSE_ALifeCreatureActor* actor);

// Call from CLevel::xrr_net_start_world, before xrr_inject_peer_gear and SLS_Default.
void xrr_seed_join_health();

// Call right after xrr_seed_join_health, still before SLS_Default: the gear
// goes in as offline children so add_online brings it up with the actor.
void xrr_inject_peer_gear();

// Carried in the AI_FLAGS `slot` byte, which monsters do not use. One at a time.
enum MonsterAbility : u8
{
    MA_NONE               = 0x00,
    MA_BURER_SHIELD       = 0x01,
    MA_BURER_GRAVI_PREP   = 0x02,
    MA_BURER_GRAVI_FIRE   = 0x03,
    MA_CONTROLLER_PSY_0   = 0x04,  // prepare
    MA_CONTROLLER_PSY_1   = 0x05,  // start (death_glide_start)
    MA_CONTROLLER_PSY_2   = 0x06,  // pull (hit)
    MA_CONTROLLER_PSY_3   = 0x07,  // end (death_glide_end)
    // Direct SetCurAnim(eAnimThreaten) growl/howl, not the CControlThreaten com.
    MA_THREATEN_ANIM      = 0x08,
    MA_BLOODSUCKER_VAMPIRE = 0x09,
    MA_BURER_ANTIAIM      = 0x0A,
    MA_RUN_ATTACK         = 0x0B,  // eControlRunAttack lunge (bloodsucker, boar, pseudogigant)
    MA_ROTATION_JUMP_L    = 0x0C,  // eControlRotationJump dodge left
    MA_ROTATION_JUMP_R    = 0x0D,  // eControlRotationJump dodge right
    MA_GIGANT_STOMP       = 0x0E,  // eControlThreaten ground stomp (pseudogigant)
    MA_POLTER_FLAME       = 0x0F,  // poltergeist flame thrower active
    MA_BURER_TELE         = 0x10,  // burer telekinesis active (hold phase)
    MA_POLTER_TELE        = 0x11,  // poltergeist telekinesis active
    MA_ATTACK_ON_RUN_L    = 0x12,  // attack-on-run swing leftward
    MA_ATTACK_ON_RUN_R    = 0x13,  // attack-on-run swing rightward
};

// MONSTER_ABILITY_EFFECT wire codes: one-shot FX, unlike the sticky MonsterAbility.
enum MonsterEffectType : u8
{
    ME_GRAVI_HIT        = 0x01,   // param1=impulse, dir
    ME_PSY_START        = 0x02,
    ME_PSY_END          = 0x03,
    ME_VAMPIRE_START    = 0x04,
    ME_VAMPIRE_END      = 0x05,
    ME_PSYDOG_AURA_ON   = 0x06,
    ME_PSYDOG_AURA_OFF  = 0x07,
    ME_GRAVI_PREPARE     = 0x08,
    ME_GRAVI_PREPARE_END = 0x09,
    ME_STOMP_HIT         = 0x0A,  // param1=hit value
    ME_POLTER_FLAME      = 0x0B,
    ME_POLTER_DEATH      = 0x0C,
    ME_POLTER_DETECT     = 0x0D,  // param1=0..1
    ME_CONTROL_HIT       = 0x0E,  // controller melee psy-shock
    ME_CONTROL_POWER_HIT = 0x0F,  // param1=stamina_hit
    ME_GRAVI_WAVE        = 0x10,  // broadcast to every peer, whoever the target is
};

// To the peer owning proxy_host_id; source_host_id is the monster.
void xrr_send_monster_ability_effect(u32 proxy_host_id,
                                     u32 source_host_id,
                                     u8  effect_type,
                                     float param1,
                                     float dir_x, float dir_y, float dir_z);

// Visual only, to every peer.
void xrr_broadcast_monster_ability_effect(u32 source_host_id,
                                          u8  effect_type,
                                          float param1,
                                          float dir_x, float dir_y, float dir_z);

// target_id is u16(-1) when the monster has no enemy.
void xrr_on_pseudogiant_stomp(u16 gigant_id, const Fvector& pos,
                              float kick_damage, float dist_max, u16 target_id);

// Host only. `action` is a MonsterControlEdge code; `arg` is 0 unless the edge
// carries jump entry-state / rotation-jump flags.
void xrr_send_monster_control_edge(u16 host_id, u8 action, u8 arg = 0);

// Host only; from CControlJump::grounding.
void xrr_send_monster_jump_ground(u16 host_id);

// Host only; from CControlJump::stop, which every termination path passes,
// including those that never ground.
void xrr_send_monster_jump_end(u16 host_id);

void xrr_send_monster_rotation_jump_end(u16 host_id);

// Call from CControllerPsyHit::deactivate: natural end and every early exit.
void xrr_send_monster_psy_hit_end(u16 host_id);

void xrr_send_monster_threaten_end(u16 host_id);

// Host only. BEGIN after a confirmed ta_activate, with the chosen
// anim_triple_death variant; END from both ta_pointbreak sites.
void xrr_send_zombie_fake_death_begin(u16 host_id, u8 triple_idx);
void xrr_send_zombie_fake_death_end(u16 host_id);

void xrr_on_phys_impulse(u16 target_id, const Fvector& hit_pos,
                         const Fvector& dir, float impulse, u16 bone_id);
void xrr_mark_phys_explosion(const Fvector& center, float radius);

// Host-driven kinematic prop on a peer: skip local collision damage.
bool xrr_is_peer_kinematic_prop(u16 id);

// Another player is talking/trading with this NPC.
bool xrr_npc_is_busy(u16 local_id);

// For the interaction HINT only, never the F-press: the host's NPC_LOCK decides that.
bool xrr_npc_talk_allowed(u16 local_id);

// True = a stock request just went out; the caller must defer the trade UI
// (the response reopens it).
bool xrr_trade_request_stock_if_needed(u16 npc_local_id);

// Call FIRST, before xrr_trade_request_stock_if_needed. True = do not open the
// trade window (a lock request is in flight, or another player holds the NPC).
bool xrr_trade_acquire_lock(u16 npc_local_id);

// Call before the loot UI opens.
void xrr_request_container_open(u16 container_local_id, bool is_corpse);

void xrr_on_talk_dialog_closed(u16 npc_local_id);

// Call BEFORE the engine trade events are sent.
void xrr_suppress_if_container(u16 from_id, u16 to_id, u16 item_id);

// Call AFTER the engine trade events.
void xrr_notify_container_move(u16 from_id, u16 to_id, u16 item_id);

// Routing
// Call BEFORE the engine trade events. True = consumed; the caller must return
// without running its local events.
bool xrr_route_transfer_item(u16 from_id, u16 to_id, u16 item_id);

// Call after feel_touch_deny. Same contract as above.
bool xrr_route_ground_pickup(u16 who_id, u16 what_id);

// Call after the CWeaponMagazined cast. True = the caller must not unload locally.
bool xrr_route_weapon_unload(CGameObject* wpn);

// Call before CanDetach. True = the caller must not detach locally.
class CWeaponMagazined;
bool xrr_route_container_addon_detach(CWeaponMagazined* wpn, pcstr addon_section);

// Call before the engine trade events.
void xrr_notify_trade_transfer(u16 from_id, u16 to_id, u16 item_id);

// Call before/after the wrapper touches CMapManager.
void xrr_on_lua_spot_added(u16 id, pcstr spot_type, pcstr hint, bool serializable);
void xrr_on_lua_spot_removed(u16 id, pcstr spot_type);

void xrr_queue_game_news(const char* caption, const char* text,
                         const char* texture_name,
                         int delay, int show_time, int type);

// Call on every successful lookup.
void xrr_note_translation(const shared_str& str_id, const shared_str& value);

// raw_key is a string id or a "first:lname" pair.
void xrr_note_name_translation(const char* raw_key, const char* translated);

// NPC talk/trade lock

enum XrrTalkResult { XRR_TALK_PROCEED, XRR_TALK_BLOCKED, XRR_TALK_REQUEST_SENT };

// REQUEST_SENT = defer the dialog; BLOCKED = a request is already pending.
XrrTalkResult xrr_talk_peer_request(u16 npc_local_id);

// True = block the dialog.
bool xrr_talk_host_is_locked(u16 npc_local_id);

void xrr_talk_host_lock(u16 npc_local_id);

void xrr_talk_release_pending();

bool xrr_is_peer_session();

// Call right after PerformIDgen(0xffff) mints a fresh id.
void xrr_note_fresh_id_mint(u16 id, const char* section);

// 0xffff = none leased; fall through to the vanilla mint.
u16 xrr_lease_draw();

bool xrr_client_alife_create_blocked(const char* what);
void xrr_set_client_alife_create_gate(bool armed);

// Gate the luabind THUNKS only, never the C++ symbols: xrr_release_entity's
// engine callers are host-directed applies that must always run.
bool xrr_peer_release_blocked_se(CSE_Abstract* se, const char* what);
bool xrr_peer_release_blocked(u16 id, const char* what);

// The same rule, silent.
bool xrr_is_host_owned_entity(u16 id);

// xrr_is_host_owned_entity plus a rate-limited log line for the refused write.
bool xrr_script_ammo_write_refused(u16 id);

// Un-pauses the device timer only.
void xrr_net_unpause_for_multiplayer();

bool xrr_session_active();

// Only answers by id: the caller restricts it to creature CSEs other than the
// local actor.
bool xrr_peer_blocks_online(u16 id);

// Poll every frame from game_loaded; while true, do not show the "Press Any Key"
// prompt and keep the world simulating behind the load screen.
bool xrr_should_hold_load();

// WAIT = re-run next frame with the load screen up; ABORT = fail the load like
// a refused connection.
enum XrrBootHold : u8 { XRR_BOOT_PROCEED, XRR_BOOT_WAIT, XRR_BOOT_ABORT };
XrrBootHold xrr_boot_hold();

// Call before M_LOAD_GAME / M_RELOAD_GAME processing begins.
void xrr_on_host_save_load(const char* save_name);

// True = refuse this save load; call before xrr_on_host_save_load.
bool xrr_block_host_save_load();

void xrr_broadcast_game_saved(const char* save_name);

// Call after the save file is written.
void xrr_on_alife_save(const char* save_name);

// Call once the rebuilt id generator holds every entity the world starts with
// (saved ids restored / all.spawn statics minted) and before any on_register().
void xrr_on_alife_ids_restored(const char* save_name, bool loaded_from_save);

// Call after the world exists, on both the save-load and new_game branches.
void xrr_on_alife_load(const char* game_name, bool loaded_from_save);

void xrr_send_peer_load_last_save_request();

// Call from the `save` command, after the on_before_save_input chain allowed it.
void xrr_send_peer_quicksave_request();

// While armed, CMainMenu::Activate(true) is a no-op on the host: a menu page
// created mid-VM-reset dangles. Cleared in game_loaded.
void xrr_arm_host_menu_block();
void xrr_clear_host_menu_block();
bool xrr_host_menu_blocked();

// While armed, IsTalking() reports true: the host is running a peer's dialog.
void xrr_set_peer_dialog_active(bool on);
bool xrr_peer_dialog_active();

void xrr_tele_on_activate  (u16 monster_id, u16 object_id, u8 monster_type, float target_height);
void xrr_tele_on_fire_t    (u16 monster_id, u16 object_id,
                             float tx, float ty, float tz, float fire_time);
void xrr_tele_on_deactivate(u16 monster_id);

class CBaseMonster;

// Bypasses the mirror-anim guard in clear_override_animation, which ability
// overrides rely on: call only when no ability override is active.
void xrr_force_clear_override_animation(CBaseMonster* bm);

void xrr_on_npc_prop_attach(u16 owner_id, pcstr section, bool attached);

// flags: 0x01 = add-to-queue (vs play_cycle), 0x02 = hand_usage/mix_in,
// 0x04 = use_movement_controller; 0xFF/0xFE/0xFD are reserved sentinels.
void xrr_send_npc_script_anim(u16 npc_id, pcstr anim, u8 flags);
void xrr_send_npc_script_anim_clear(u16 npc_id);

// XRR_AIM_TARGET_SELF maps to Actor(); nullptr when nothing wears the id.
class CObject;
CObject* xrr_resolve_aim_target(u16 host_id);

// Player-proxy nameplates
// Call right after Game().OnRender(): the head-bone projection must use the
// Device.mFullTransform the world was drawn with.
void xrr_render_nameplates();

void xrr_nameplates_reset();

// Same CLevel::OnRender slot as the nameplates.
void xrr_render_net_health();

// The render path must read this atomic snapshot, never the setting: OnRender
// runs concurrently with the alife secondary thread.
void xrr_nameplates_set_show(bool on);

// Co-op ping/tag
void xrr_tag_keypress();

// Call from CHUDManager::RenderUI: the quads need the UI render phase.
void xrr_render_tags();

// Co-op text chat
void xrr_render_chat();

void xrr_chat_toggle_input();

// Wounded / rescue-teammate
// Every seam below is inert unless the feature is armed (≥ 2 connected players,
// or xrr_wounded_debug).

class CActor;

// Call at the TOP of UpdateCondition, ahead of its godmode / g_Alive early-outs:
// a lethal script write leaves g_Alive() false and the callers' death check runs
// the moment UpdateCondition returns.
void xrr_wounded_on_external_health(CActor* actor);

// Wrap inherited::UpdateCondition(): prev/new health around the one tick that
// applies it.
void xrr_wounded_on_condition_update(CActor* actor, float prev_health, float new_health);

// Wrap inherited::ConditionHit; scales the staged m_fDeltaHealth increment, not
// the config-shared m_fHealthHitPart.
void xrr_wounded_scale_staged_hit(CActor* actor, float delta_before, float& delta_staged);

// Call at the before-hit script callback: a mod may veto the hit there, before
// ConditionHit.
void xrr_wounded_note_hit(CActor* actor);

// bleeding_speed is this tick's health cost, dt its game-second span.
void xrr_wounded_clamp_bleed(CObject* obj, float dt, float& bleeding_speed);

// nullptr = vanilla per-part selection runs untouched.
pcstr xrr_wounded_full_body_clip(CActor* actor, u32 mstate);

struct MotionID;

// The local player's own phased gesture, so their third-person body plays what
// the other machines see. Invalid for any other actor and outside a session.
MotionID xrr_local_full_body_motion(CActor* actor, const MotionID& current_legs);

// Call only when m_xrr_wounded is set.
float xrr_wounded_move_scale();

bool xrr_wounded_rescue_locks_move(CActor* actor);

// "xrr_wounded_debug <on|off|enter|exit>"
void xrr_wounded_debug_cmd(const char* args);

void xrr_render_wounded();

void xrr_wounded_render_destroy();

// A loose gamedata install has no per-file layering, so one message_box.xml wins
// whole; xrRazom's "msg_box_xrr_" templates get their own file. Others unchanged.
LPCSTR xrr_message_box_xml_file(LPCSTR box_template);

// Time authority
// change_game_time is the chokepoint every Lua clock jump goes through: the host
// owns the clock, peer jumps no-op.

// Lets the peer's authorized TIME_SYNC apply through the chokepoint. Nests.
class XrrTimeSyncApplyGuard
{
public:
    XrrTimeSyncApplyGuard();
    ~XrrTimeSyncApplyGuard();
private:
    bool m_prev;
};

// Call before the vanilla apply; true = block.
bool xrr_time_advance_blocked(u32 days, u32 hours, u32 mins);

// While armed, a peer's next blocked jump is forwarded to the host instead of
// dropped. Always disarm after the call.
void xrr_time_advance_arm(u8 reason);
void xrr_time_advance_disarm();

// Call after the vanilla apply.
void xrr_on_engine_time_advanced();

// change_game_time without its floor to whole minutes, which cannot close a
// sub-minute gap.
void xrr_apply_clock_delta_ms(u64 delta_ms);

// Bypasses the peer-local chokepoint like the delta apply.
void xrr_apply_time_factor(float tf);

// The alife clock as of this instant: game_time() samples dwTimeGlobal once per
// frame and reads stale inside a long frame. Zero with no alife.
u64 xrr_game_time_now_ms();

// True when applied; the caller then fires the Lua OnTimeAdvanced latches.
bool xrr_time_advance_host_apply(u32 sender_conn, u16 minutes, u8 reason);

// DLL statics outlive the script VM, so call this at session teardown.
void xrr_time_authority_reset();

// Call before the vanilla apply; true = block.
bool xrr_time_factor_blocked(float tf);

// Call after the vanilla apply; prev = the factor before it.
void xrr_on_engine_time_factor_changed(float prev);

// Engine slow-mo is refused during a session; restoring 1.0 always passes.
bool xrr_device_time_factor_blocked(float requested);

// Call after a script-started weather FX took; host-only scripts start them.
void xrr_on_weather_fx_started(pcstr name);

// Load-time source rewrites from $game_config$\xrr_rewrites\*.ltx; no-ops
// without that folder.
#include <string>
struct lua_State;
// True with the rewritten source in `out`.
bool xrr_rewrite_script_source(const char* ns_name, const char* src, size_t len, std::string& out);
// Call after the package library opens.
void xrr_install_lua_rewrite_searcher(lua_State* L);
// pSettings never reads those files, so the HELLO config fingerprint folds them
// in here. Returns `crc` unchanged when the folder is absent.
u32 xrr_rewrite_files_fingerprint(u32 crc);

