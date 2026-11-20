#include "stdafx.h"
#include "pch_script.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"

// Fires when a scheduled NPC sound actually begins, so peers never hear one early
// or one the host culled. sound_name is the source path relative to the sounds
// root, lowercase, without extension. The synchro mask and bone let a mirror
// replay it through its own CSoundPlayer.

void xrr_on_npc_sound_play(pcstr sound_name, float x, float y, float z, u16 object_id,
                           u32 synchro_mask, pcstr bone_name)
{
    XrrHost* host = xrr_host();
    if (!host)                         return;
    if (!host->net.has_active_peers()) return;
    if (!sound_name || !sound_name[0]) return;

    XrrWriter writer;
    writer.w_str(sound_name);
    writer.w_f32(x);
    writer.w_f32(y);
    writer.w_f32(z);
    writer.w_u16(object_id);
    writer.w_u32(synchro_mask);
    writer.w_str(bone_name ? bone_name : "");
    host->net.send_rpc_all(XrrMsgType::SOUND, writer.buf);
}
