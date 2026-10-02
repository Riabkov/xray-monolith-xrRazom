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

    void UpdateCL() override;

    // *_item_id are the sender's ids, 0xFFFF = none (a worn slot is emptied to match).
    // The weapon id disambiguates two same-section items in the avatar's real inventory.
    void apply_equipped(pcstr visual, pcstr weapon, u8 active_slot, u8 addon_state,
                        u8 fire_mode, u8 gl_mode, pcstr detector,
                        pcstr torch_sec, u8 lights, u16 weapon_item_id,
                        u16 outfit_item_id, u16 helmet_item_id);

    // An item arriving can complete a pending reconcile_worn_gear.
    void OnItemTake(CInventoryItem* inventory_item) override;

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

    // The only way the avatar dies: apply_player_state clamps streamed health above zero.
    void apply_death();

    // active_item() alone misreports a strapped weapon as in hand.
    bool xrr_weapon_strapped() const { return m_xrr_strapped; }

    // Relays to the owning peer and never applies locally: avatar health is owner-authoritative.
    void Hit(SHit* pHDS) override;

    // Bypasses CActor::Die, which is written for THE player (death camera, game_over tutorial).
    void Die(CObject* who) override;

    // The server entity is a plain CSE_ALifeCreatureActor: skip CActorMP's MP wire format.
    void net_Export(NET_Packet& P) override { actor_inherited::net_Export(P); }
    void net_Import(NET_Packet& P) override { actor_inherited::net_Import(P); }
    BOOL net_Relevant() override { return actor_inherited::net_Relevant(); }

    // Skips CActorMP's vanilla-MP GEG_PLAYER_USE_BOOSTER path.
    void OnEvent(NET_Packet& P, u16 type) override { actor_inherited::OnEvent(P, type); }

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

    bool xrr_torso_pitch_active() override;

    void g_WeaponBones(int& L, int& R1, int& R2) override;

    void g_fireParams(const CHudItem* pHudItem, Fvector& P, Fvector& D) override;

private:
    void apply_strap_transition(bool want_strapped);
    void update_strap_transition();

    void reconcile_worn_gear();
    void reconcile_worn_slot(u16 slot, u16 want_id);

    XrrDeviceTorso m_xrr_device_torso;

    xr_string m_xrr_detector_sec;

    // Use-item prop teardown deadline, 0 = none.
    u32 m_xrr_prop_end_ms{ 0 };

    // CBlend fires the end callback only for stop-at-end clips, so the looped
    // xrr_use_* overlays are released at the wire duration instead. 0 = none.
    u32      m_xrr_use_end_ms{ 0 };
    MotionID m_xrr_use_motion;

    // Full-body gesture routed to xrr_full_body_motion(); end 0 = none.
    MotionID m_xrr_full_body_motion;
    u32      m_xrr_full_body_end_ms{ 0 };

    XrrPhasedGesture m_phased;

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

    // 0xFFFF = empty. Until the first PLAYER_EQUIPPED the spawn-time placement stands.
    bool m_xrr_gear_known{ false };
    u16  m_xrr_want_outfit_id{ u16(-1) };
    u16  m_xrr_want_helmet_id{ u16(-1) };

    // 0 = none, 1 = holstering (slings at the deadline), 2 = drawing.
    u8  m_strap_anim_kind{ 0 };
    u32 m_strap_anim_until_ms{ 0 };

    // Strap bone ids cached per weapon: LL_BoneID is a string lookup run every frame.
    // BI_NONE = bone absent on this skeleton; object id u16(-1) = cache empty.
    int m_xrr_strap_bone0{ BI_NONE };
    int m_xrr_strap_bone1{ BI_NONE };
    u16 m_xrr_strap_object_id{ u16(-1) };
};
