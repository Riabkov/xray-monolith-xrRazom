#pragma once

// Player: the avatar's footsteps and weapon, the wounded / rescue state, full-body and
// outfit gestures, nameplates, tags, chat, voice and the co-op message box.

class CObject;
class CGameObject;
class CEntityAlive;
class CActor;
struct MotionID;

// Call after the engine's own positional step, for a player-dummy avatar only.
void xrr_on_avatar_footstep(CGameObject* avatar, pcstr material, float power);

// A slung weapon stays the avatar's active item, so ActiveItem() alone misreports it.
bool xrr_avatar_weapon_in_hands(const CActor* avatar);

// Player-proxy nameplates, then the connection-health warning. Call right after
// Game().OnRender(): the head-bone projection must use the Device.mFullTransform
// the world was drawn with.
void xrr_render_world_overlays();

// Co-op ping/tag
void xrr_tag_keypress();
// The tag key on the PDA map: object_id 0xFFFF pings the point.
void xrr_tag_place_from_map(const char* level_name, const Fvector& pos, u16 object_id);

// Tags, the wounded HUD, then the chat. Call from CHUDManager::RenderUI: the quads
// need the UI render phase.
void xrr_render_hud();

// Co-op text chat
void xrr_chat_toggle_input();

// The talk key's press and release edges: held to talk in push-to-talk, a press toggles
// the mic mute in open mic. A no-op without a session or with voice off.
void xrr_voice_ptt(bool down);

// Emotes
void xrr_emote_keypress();

// The local player is emoting in third person. False for every other actor.
bool xrr_emote_playing(const CActor* actor);

// Call ahead of the script key callbacks. True = the press only ended the emote; keys
// that must keep working (movement, chat, pause) and an open dialog's keys are not taken.
bool xrr_emote_takes_key(int action);

// Wounded / rescue-teammate
// The xrr_wounded_* seams are inert unless armed: a session with ≥ 2 players and the
// xrr_rescue rule on, or xrr_wounded_debug.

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

// The local player's own phased gesture, so their third-person body plays what
// the other machines see. Invalid for any other actor and outside a session.
MotionID xrr_local_full_body_motion(CActor* actor, const MotionID& current_legs);

// The wearer put an outfit on or took it off; the local player's body plays the
// outfit-change gesture, in a session or not. Other actors are ignored.
void xrr_on_outfit_worn_changed(CActor* actor);

// Call only when m_xrr_wounded is set.
float xrr_wounded_move_scale();

// A rescue hold pins the local rescuer: movement, look and actor keys, the same
// way IsTalking() pins a conversation. False for every other actor.
bool xrr_wounded_rescue_locks_input(CActor* actor);

// Non-allowlisted keys are swallowed while the local player is downed.
// False whenever not locally downed.
bool xrr_wounded_input_blocked(int key, int action);

// The local actor or an avatar is downed: the AI's counterpart of a wounded stalker.
bool xrr_is_player_downed(const CEntityAlive* entity);

// Call last in cam_Update's HUD-FOV block; returns fov unchanged outside a hold.
float xrr_wounded_rescue_hud_fov(CActor* actor, float fov);

// A loose gamedata install has no per-file layering, so one message_box.xml wins
// whole; xrRazom's "msg_box_xrr_" templates get their own file. Others unchanged.
LPCSTR xrr_message_box_xml_file(LPCSTR box_template);
