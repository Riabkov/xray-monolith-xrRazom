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

    static XrrHitWire from(const SHit& hit)
    {
        XrrHitWire wire;
        wire.power = hit.power;
        wire.dir = hit.dir;
        wire.bone = hit.boneID;
        wire.hit_type = static_cast<u8>(hit.hit_type);
        wire.impulse = hit.impulse;
        wire.weapon = hit.weaponID;
        wire.armor_piercing = hit.armor_piercing;
        wire.aim_bullet = hit.aim_bullet;
        return wire;
    }

    void write(XrrWriter& writer) const
    {
        writer.w_f32(power);
        writer.w_vec3(dir);
        writer.w_u16(bone);
        writer.w_u8(hit_type);
        writer.w_f32(impulse);
        writer.w_u16(weapon);
        writer.w_f32(armor_piercing);
        writer.w_u8(aim_bullet ? 1 : 0);
    }

    static XrrHitWire read(XrrReader& rd)
    {
        XrrHitWire wire;
        wire.power = rd.r_f32();
        wire.dir = rd.r_vec3();
        wire.bone = rd.r_u16();
        wire.hit_type = rd.r_u8();
        wire.impulse = rd.r_f32();
        wire.weapon = rd.r_u16();
        wire.armor_piercing = rd.r_f32();
        wire.aim_bullet = rd.r_u8() != 0;
        return wire;
    }

    SHit to_shit(CObject* who) const
    {
        Fvector hit_dir = dir;
        Fvector bone_pos; bone_pos.set(0.f, 0.f, 0.f);
        SHit hit(power, hit_dir, who, bone, bone_pos, impulse,
               static_cast<ALife::EHitType>(hit_type), armor_piercing, aim_bullet);
        hit.weaponID = weapon;
        return hit;
    }
};
