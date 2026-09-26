#pragma once
// The wire shape of every SHit that crosses the wire, minus routing (who hit
// whom stays with the message). p_in_bone_space is wound placement and stays zero.
// weaponID must ride along: receiving scripts drop a hit whose weapon fails to resolve.
#include "xrr_buf.h"
#include "alife_space.h"   // Hit.h needs ALife::EHitType already visible
#include "Hit.h"

struct XrrHitWire
{
    float   power;
    Fvector dir;
    u16     bone;
    u8      hit_type;
    float   impulse;
    u16     weapon;
    float   armor_piercing;
    bool    aim_bullet;

    static XrrHitWire from(const SHit& h)
    {
        XrrHitWire x;
        x.power = h.power;
        x.dir = h.dir;
        x.bone = h.boneID;
        x.hit_type = static_cast<u8>(h.hit_type);
        x.impulse = h.impulse;
        x.weapon = h.weaponID;
        x.armor_piercing = h.armor_piercing;
        x.aim_bullet = h.aim_bullet;
        return x;
    }

    void write(XrrWriter& w) const
    {
        w.w_f32(power);
        w.w_vec3(dir);
        w.w_u16(bone);
        w.w_u8(hit_type);
        w.w_f32(impulse);
        w.w_u16(weapon);
        w.w_f32(armor_piercing);
        w.w_u8(aim_bullet ? 1 : 0);
    }

    static XrrHitWire read(XrrReader& rd)
    {
        XrrHitWire x;
        x.power = rd.r_f32();
        x.dir = rd.r_vec3();
        x.bone = rd.r_u16();
        x.hit_type = rd.r_u8();
        x.impulse = rd.r_f32();
        x.weapon = rd.r_u16();
        x.armor_piercing = rd.r_f32();
        x.aim_bullet = rd.r_u8() != 0;
        return x;
    }

    SHit to_shit(CObject* who) const
    {
        Fvector d = dir;
        Fvector bone_pos; bone_pos.set(0.f, 0.f, 0.f);
        SHit h(power, d, who, bone, bone_pos, impulse,
               static_cast<ALife::EHitType>(hit_type), armor_piercing, aim_bullet);
        h.weaponID = weapon;
        return h;
    }
};
