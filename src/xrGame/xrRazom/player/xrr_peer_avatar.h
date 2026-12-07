#pragma once
#include "../../actor_mp_client.h"
#include "../mirror/xrr_device_torso.h"
#include "xrr_phased_gesture.h"

struct SHit;

// CActor-derived client entity for a peer player's body, animated by the engine's
// own remote-actor branch of shedule_Update once NET/NET_A are fed. Never THE player.
// [xrr_avatar]'s script_binding must never be bind_stalker's: a second
// actor_init clobbers db.actor.
class CXrrPeerAvatar : public CActorMP
{
    typedef CActorMP inherited;
    typedef CActor   actor_inherited;

public:
    BOOL net_Spawn(CSE_Abstract* DC) override;

    void apply_player_state(u16 mask,
                            const Fvector& pos, float body_yaw,
                            float torso_yaw, float torso_pitch, float torso_roll,
                            float health, u32 mstate_bits, u8 flags, u8 active_slot,
                            bool have_vel, const Fvector& vel,
                            bool have_phys, const Fquaternion& phys_quat,
                            const Fvector& phys_lin_vel, u32 lag_ms);

    // Vanilla process_packet's older-stamp reject, on the sender's PLAYER_STATE sequence:
    // the buffers carry arrival times, so they cannot order samples themselves.
    bool accept_state_seq(u16 seq);

    u32 xrr_wire_mstate() const { return m_xrr_wire_mstate; }

    void UpdateCL() override;

    // Resolves the head clips against the new visual's OMF set.
    void OnChangeVisual() override;

    // CActor::net_Destroy drops m_holder without detaching, leaving the car's Owner() dangling.
    void net_Destroy() override;

    // A seated avatar's character is destroyed; a CrPr armed before seating must not run it.
    void PH_B_CrPr() override { if (Holder()) return; inherited::PH_B_CrPr(); }

    // Always leaves the seat: the player's own machine has already decided the exit.
    void leave_seat();

    // *_item_id are the sender's ids, 0xFFFF = none (a worn slot is emptied to match).
    // The weapon id disambiguates two same-section items in the avatar's real inventory.
    void apply_equipped(pcstr visual, pcstr weapon, u8 active_slot, u8 addon_state,
                        u8 fire_mode, u8 gl_mode, u16 device_id,
                        u8 lights, u16 weapon_item_id,
                        u16 outfit_item_id, u16 helmet_item_id, u16 torch_item_id,
                        u16 worn_light_id);

    // An item arriving can complete a pending reconcile_worn_gear.
    void OnItemTake(CInventoryItem* inventory_item) override;

    // The held device leaving the avatar gets its own attach offset back.
    void OnItemDrop(CInventoryItem* inventory_item, bool just_before_destroy) override;

    // The held device attaches by id: the actor's list names torches only, and the
    // belt rule refuses a slot item. Never a device hold_device left unattached:
    // vanilla's drop and slot paths attach whatever this admits.
    bool can_attach(const CInventoryItem* inventory_item) const override;

    // eReload puppets the sender's reload phase; any other state releases the puppet.
    void apply_weapon_state(u8 weapon_state, u8 substate);

    // substate == XRR_WSE_SUB_MISSILE marks a CMissile edge (its states collide
    // numerically with CWeapon's). aux is per-state; eSwitch: the post-flip GL mode.
    void apply_weapon_edge(u8 weapon_state, u8 substate, u8 aux);

    void apply_grenade_throw(pcstr section, u32 host_grenade_id,
                             const Fvector& origin, const Fvector& velocity);

    // The sender's own g_fireParams ray, from ACTOR_SHOTS.
    void set_shot_ray(const Fvector& fire_pos, const Fvector& fire_dir)
    {
        m_xrr_shot_pos = fire_pos;
        m_xrr_shot_dir = fire_dir;
        m_xrr_has_shot_ray = true;
    }

    // Fallback swing only: no-ops when the WPN_STATE_EDGE relay already runs the throw.
    void drive_throw_pose(pcstr section);

    // flags: 0x08 = cancel, 0x10 = play a full-body-authored clip as a torso overlay,
    // 0x40 = an edge of a phased set (XrrPhasedGesture).
    void play_use_anim(pcstr motion, u8 flags, float duration_sec, pcstr item_section);

    void note_detector_section(pcstr detector);

    // Use-animation prop (the guitar), visual only; null or "" removes it.
    void ensure_prop(pcstr section);

    // The player's own bolt is never replicated, so a peer mints the avatar a local one.
    void mint_local_bolt(pcstr section);

    // The setup drain's avatar step. netid keys a PLAYER_EQUIPPED that arrived before the avatar.
    void on_mirror_setup(u64 netid, u8 weap_slot, pcstr weap_sec);

    // The only way the avatar dies: apply_player_state clamps streamed health above zero.
    void apply_death();

    // active_item() alone misreports a strapped weapon as in hand.
    bool xrr_weapon_strapped() const { return m_xrr_strapped; }

    // Relays to the owning peer and never applies locally: avatar health is owner-authoritative.
    void Hit(SHit* pHDS) override;

    // Bypasses CActor::Die, which is written for THE player (death camera, game_over tutorial).
    void Die(CObject* who) override;

    // The server entity is a plain CSE_ALifeCreatureActor: skip CActorMP's MP wire format.
    void net_Export(NET_Packet& packet) override { actor_inherited::net_Export(packet); }
    void net_Import(NET_Packet& packet) override { actor_inherited::net_Import(packet); }
    BOOL net_Relevant() override { return actor_inherited::net_Relevant(); }

    // Skips CActorMP's vanilla-MP GEG_PLAYER_USE_BOOSTER path.
    void OnEvent(NET_Packet& packet, u16 type) override { actor_inherited::OnEvent(packet, type); }

    // CActor's version keys its interval on a function-local static shared by every
    // CActor, so an avatar running it starves the local player's belt/outfit update.
    void UpdateArtefactsOnBeltAndOutfit() override {}

    // An avatar has no info set of its own: a script running with db.actor swapped
    // to it must give to, and read, the local player's.
    void TransferInfo(shared_str info_id, bool add_info) const override;
    bool HasInfo(shared_str info_id) const override;

protected:
    void cam_Set(EActorCameras style) override;

    void make_Interpolation() override;

    MotionID xrr_device_torso_motion(u32 mstate_rl, u32 moving_idx) override;

    MotionID xrr_full_body_motion() override;

    MotionID xrr_head_motion() override;

    bool xrr_torso_pitch_active() override;

    void g_WeaponBones(int& left_bone, int& R1, int& R2) override;

    void g_fireParams(const CHudItem* pHudItem, Fvector& fire_pos, Fvector& fire_dir) override;

private:
    void apply_strap_transition(bool want_strapped);
    void update_strap_transition();

    void reconcile_worn_gear();
    void reconcile_worn_slot(u16 slot, u16 want_id);
    CInventoryItem* find_inventory_item(u16 id);   // nullptr for 0xFFFF or not arrived
    void restore_seated_pose();
    // A lit item worn outside every slot: a point light on the forearm, built from
    // the real item's light_section.
    void reconcile_worn_light();
    void update_worn_light();
    // The real hand device, attached to its bone through the engine's attachment owner.
    void reconcile_held_device();
    void hold_device(CInventoryItem* item);
    void release_held_device(CInventoryItem* item);

    XrrDeviceTorso m_xrr_device_torso;

    xr_string m_xrr_detector_sec;

    u16       m_xrr_device_id{ u16(-1) };   // the item held; 0xFFFF = none
    bool      m_xrr_device_attached{ false };   // false for binoculars and a missing bone

    // What is attached; the attachment dies with the object.
    xr_string m_xrr_prop_sec;

    ref_light m_xrr_worn_light;
    u16       m_xrr_worn_light_item{ u16(-1) };   // the item the light was built from
    // Re-resolved on every reconcile: ChangeVisual may renumber the skeleton.
    u16       m_xrr_worn_light_bone{ BI_NONE };

    // Use-item prop teardown deadline, 0 = none.
    u32 m_xrr_prop_end_ms{ 0 };

    // Full-body gesture routed to xrr_full_body_motion(); end 0 = none.
    MotionID m_xrr_full_body_motion;
    u32      m_xrr_full_body_end_ms{ 0 };

    XrrPhasedGesture m_phased;

    // The player's netid in the dummies registry, the voice module's speaker key; 0 until
    // registered. Cached because the registry is main-tick state.
    u64      m_xrr_netid{ 0 };
    MotionID m_xrr_head_talk;
    MotionID m_xrr_head_idle;
    bool     m_xrr_was_seated{ false };

    bool m_xrr_strapped{ false };

    Fvector m_xrr_shot_pos{ 0, 0, 0 };
    Fvector m_xrr_shot_dir{ 0, 0, 1 };
    bool    m_xrr_has_shot_ray{ false };

    // |phys_lin_vel| of the last PLAYER_PHYS slice. Not the wire "vel" field:
    // that is NET_SavedAccel, ~10x the speed.
    float m_xrr_wire_speed{ 0.f };

    // Movement word of the last AI_FLAGS slice, as sent. Not mstate_real: local
    // validation and interpolation rewrite that between packets.
    u32 m_xrr_wire_mstate{ 0 };

    u16  m_xrr_state_seq{ 0 };
    bool m_xrr_state_seq_known{ false };

    // 0xFFFF = empty. Until the first PLAYER_EQUIPPED the spawn-time placement stands.
    bool m_xrr_gear_known{ false };
    u16  m_xrr_want_outfit_id{ u16(-1) };
    u16  m_xrr_want_helmet_id{ u16(-1) };
    u16  m_xrr_want_torch_id{ u16(-1) };
    u16  m_xrr_want_worn_light_id{ u16(-1) };
    u16  m_xrr_want_device_id{ u16(-1) };
    // Kept apart from the seat so a torch arriving after its PLAYER_EQUIPPED lights.
    bool m_xrr_want_torch_lit{ false };
    bool m_xrr_want_device_lit{ false };

    // 0 = none, 1 = holstering (slings at the deadline), 2 = drawing.
    u8  m_strap_anim_kind{ 0 };
    u32 m_strap_anim_until_ms{ 0 };

    // Strap bone ids cached per weapon: LL_BoneID is a string lookup run every frame.
    // BI_NONE = bone absent on this skeleton; object id u16(-1) = cache empty.
    int m_xrr_strap_bone0{ BI_NONE };
    int m_xrr_strap_bone1{ BI_NONE };
    u16 m_xrr_strap_object_id{ u16(-1) };
};
