#include "stdafx.h"
#include "pch_script.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"

// Fires when a scheduled NPC sound actually begins, so peers never hear one early
// or one the host culled. sound_name is the source path relative to the sounds
// root, lowercase, without extension.

void xrr_on_npc_sound_play(pcstr sound_name, float x, float y, float z, u16 object_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr)                          return;
    if (!mgr->is_host())               return;
    if (!mgr->has_active_peers())      return;
    if (!sound_name || !sound_name[0]) return;

    XrrWriter w;
    w.w_str(sound_name);
    w.w_f32(x);
    w.w_f32(y);
    w.w_f32(z);
    w.w_u32(object_id);
    mgr->send_rpc_all(XrrMsgType::SOUND, w.buf);
}
