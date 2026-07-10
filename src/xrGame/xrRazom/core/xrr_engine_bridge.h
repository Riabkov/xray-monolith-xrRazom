#pragma once

// Thin bridge between vanilla engine code and xrRazom networking.
// Engine files include only this header — they see no xrRazom internals.

// Called from CInventoryOwner::OnReceiveInfo when the actor acquires a new
// info portion (via dialog, task completion, or direct Lua give_info_portion).
// No-op when no active session. Originator-skip semantics: peer→host→other peers.
void xrr_on_actor_info_portion(const char* info_id);

// Called from CInventoryOwner::OnDisableInfo when the actor loses an info
// portion (via dialog <disable_info>, condlist effect, or Lua disable_info_portion).
// Symmetric to xrr_on_actor_info_portion. No-op when no active session.
void xrr_on_actor_info_portion_disabled(const char* info_id);

// Returns true when the given entity id is a peer-mirror NPC spawned by xrRazom.
// Use this instead of Local()/Remote() flags — those gate dormant vanilla MP paths
// and must not be repurposed for xrRazom mirror detection.
bool xrr_is_mirror_npc(u16 id);

// Returns true when the given local entity id is a player-dummy proxy (the
// remote player's avatar). Subset of xrr_is_mirror_npc — use this when behavior
// must apply only to remote-player avatars, not generic NPC mirrors.
bool xrr_is_player_dummy(u16 id);

// Personal-goodwill fallback for player-dummy proxies, called from
// RELATION_REGISTRY::GetGoodwill when no explicit from→to entry exists. Quest
// scripts force-set NPC personal goodwill toward the ACTOR only (ForceSetGoodwill
// bakes in a community-cancelling offset — e.g. +2000 makes ISG neutral to the
// actor in Operation Afterglow); without this fallback those NPCs stay
// community-hostile to peer proxies. Returns true and fills `goodwill` with the
// NPC's stored goodwill toward the actor when `to` is a player dummy that has no
// entry of its own (an explicit npc→proxy entry always wins — per-peer combat
// aggro is untouched). False outside a session, so vanilla is byte-identical.
bool xrr_proxy_goodwill_fallback(u16 from, u16 to, int& goodwill);

// Returns true when the given local entity id is a peer-side mirror CORPSE (a
// mirror NPC that has died — no longer xrr_is_mirror_npc, but still uid-mapped).
// Used in CAI_Stalker::Hit / CBaseMonster::Hit to relay a peer's shot on a dead
// body to the host (which shoves the authoritative ragdoll; the reaction streams
// back via CORPSE_POSE). False outside an active session, so vanilla is untouched.
bool xrr_is_mirror_corpse(u16 id);

class CPhysicsShellHolder;
// Called from CActor's use handler (ActorInput.cpp) when the actor PHCaptures an
// object to drag it. On a PEER dragging a mirror CORPSE, relays the grab to the
// host (whose proxy PHCaptures the authoritative ragdoll) and returns true so the
// caller SKIPS the local capture — the peer's mirror is host-authoritative playback,
// so a local capture would just fight the CORPSE_POSE stream. Returns false for the
// host, non-corpse objects, or outside a session → caller does the normal capture.
bool xrr_corpse_drag_capture(CPhysicsShellHolder* obj, u16 element);

// Called from the same use handler on any release/use-press. If this peer was
// drag-relaying a corpse, relays the release (host proxy PHReleases) and returns
// true. No-op (false) otherwise. Pairs with xrr_corpse_drag_capture as the toggle.
bool xrr_corpse_drag_release();

// True on the host while a Bar-arena monster fight is in its walk-in phase
// (the local actor has bar_arena_spawn_monstr but not yet bar_arena_monstr_ready).
// The arena monster is community-hostile to ALL players (the trace showed
// relActor=1); vanilla relies on the player being unreachable behind the closed
// arena door during walk-in, but the mobile peer proxy gets perceived and chased
// out of the pit, so the monster never reaches its waypoint and the fight never
// starts. The monster enemy gates use this to suppress proxy acquisition for that
// window only; once the fight begins the proxy is a normal enemy again, so both
// players are engaged. False off-host / solo / outside the window. Cheap (<=2
// actor info-portion lookups, only ever reached for a player-dummy target).
bool xrr_arena_walkin_active();

// Returns true when the friendly-fire / PvP MCM toggle is on. When true, player
// dummies are NOT marked invulnerable to peer-local damage — peer's bullets and
// other local hit sources land on the proxy normally. Real damage propagation
// to the remote actor is TBD.
bool xrr_friendly_fire();

// Returns true when the given entity id is a CTorch we spawned on a player
// proxy via MirrorRegistry::ensure_torch. Used by Lua-binding guards
// (alife release / enable_attachable_item) to protect network-owned torches
// from sr_light's per-tick strip routine.
bool xrr_is_mirror_torch_item(u16 id);


// Called from CMissile::Throw when an NPC's stalker throws a grenade.
// thrower_id is the host stalker's id; grenade_id is the host's m_fake_missile
// id (i.e. the actual flying CGrenade entity). Peers record host_grenade_id ↔
// peer_local_grenade_id in xrr_mirror_map so host-authoritative messages about
// the grenade (PHYS_STATE_BULK, TELE_GRAB) resolve correctly on peer.
// No-op when there are no peers or when the thrower is a mirror NPC.
void xrr_send_grenade_throw(u32 thrower_id, u32 grenade_id, pcstr section);

struct SHit;
// Called from CEntityAlive::Hit when the local actor damages a mirrored NPC on peer side.
// Sends PEER_NPC_HIT (reliable, peer→host) so the host can apply the damage to the
// authoritative NPC and trigger faction goodwill cascade with the peer's proxy as attacker.
// No-op on host, outside an active session, for player-dummy targets, or non-actor attackers.
void xrr_send_peer_npc_hit(u16 target_client_id, const SHit& hit);

// Called from CCustomMonster::Hit before the invulnerability gate when an NPC hits a
// player-dummy proxy on the host. Sends NPC_HIT_PEER (reliable, host→peer) so the peer
// applies the damage to their local actor even though the proxy itself is immune.
// No-op on peer, outside an active session, or when target is not a player dummy.
void xrr_relay_npc_hit_to_peer(u16 target_local_id, const SHit& hit);

// PvP companion to xrr_send_peer_npc_hit: when the local (peer-side) actor lands a
// hit on a player-dummy (host as seen from peer), relays PEER_ACTOR_HIT to the host
// so it applies authoritative damage to its own actor. No-op on host, outside an
// active session, when target is not a player dummy, when attacker is not the local
// actor, or when xrr_friendly_fire() is off. No goodwill cascade — PvP doesn't
// touch faction relations.
void xrr_send_peer_actor_hit(u16 target_client_id, const SHit& hit);

// Called from CMissile::Throw when the local actor (player) throws a grenade.
// grenade_id is the local m_fake_missile id — peer→host uses peer-local id,
// host→other-peers uses host's id (host rewrites the field before relay).
// Receiver spawns a mirror grenade attached to the sender's player dummy.
// No-op when no host session is active.
void xrr_send_player_grenade_throw(pcstr section, u32 grenade_id,
                                   float ox, float oy, float oz,
                                   float vx, float vy, float vz);

// Called from CMissile::net_Destroy when a flying missile (grenade) is
// destroyed. Erases the host_id ↔ peer_local_id mapping so a future grenade
// that happens to inherit the same local id isn't misrouted by a stale entry.
// No-op outside an active session.
void xrr_on_missile_destroy(u16 local_id);

// Called from bloodsucker vampire execute when targeting a peer proxy.
// Sends MONSTER_ABILITY_EFFECT ME_VAMPIRE_START/END to the peer.
void xrr_on_vampire_start(u16 target_id, u16 source_id);
void xrr_on_vampire_end(u16 target_id, u16 source_id);

// Host → specific peer: send a poltergeist's per-peer detection factor (0..1) so the
// peer drives its OWN screen tint / radar visibility from its OWN proximity, computed
// authoritatively on the host. source_host_id = the poltergeist; proxy_host_id = the
// peer's avatar proxy. No-op outside an active session / if proxy isn't a player dummy.
void xrr_send_polter_detection(u16 source_host_id, u16 proxy_host_id, float factor);

class CEntityAlive;
// Find the nearest alive player-dummy proxy within max_dist of the given position.
// Returns nullptr if no session or no proxy in range. Used by monster AI to
// redirect ability targeting from Actor to the proxy that's actually nearby.
CEntityAlive* xrr_find_nearest_proxy(const Fvector& pos, float max_dist);

// Fill `out` with the local entity ids of all registered player-dummy proxies
// (capped at `cap`); returns the count. Empty when no manager / no dummies —
// in SOLO the registry is empty, so callers' loops are natural no-ops. Used by
// monster AI (enemy memory, controller tube scan) to consider peer avatars the
// way the vanilla code considers the actor.
u32 xrr_player_dummy_ids(u16* out, u32 cap);

// Peer-side: erase the mirror-registry record for this LOCAL mirror id so a
// late host ENTITY_RELEASED for it is a harmless no-op. Used by one-hit-kill
// visual fakes (psy-dog phantoms) that the peer destroys locally without
// waiting for the host round-trip. No-op when the id is not a known mirror.
void xrr_mirror_forget(u16 local_id);

// Host-side: broadcast ENTITY_RELEASED for an entity the host is about to
// GE_DESTROY outside the normal alife-release seam (psy-dog phantoms are
// client-only objects with no CSE). No-op on peer / solo / no session.
void xrr_send_entity_released(u16 host_id);

// Returns the squared distance from `pos` to the nearest connected peer's
// avatar, or -1.f when there is nothing to add — i.e. on a peer process,
// in single-player, or on a host with no peers. Reads a per-frame cache refreshed
// in XrrNetManager::update (no net_Find / no Lua), so it's cheap to call once per
// scheduled NPC. Used by CCustomMonster::shedule_Scale to extend the engine's
// distance-based AI-think throttle "bubble" around every peer, not just the host
// camera — so NPCs near a remote peer are fully simulated instead of decaying to
// the ~1 Hz far-schedule the broadcast then tries (and fails) to stream smoothly.
float xrr_nearest_peer_dist_sq(const Fvector& pos);

// Per-player a-life online bubble. Given an object's a-life position and the
// distance already computed to the host actor, returns the SMALLER of that and
// the nearest live peer-proxy distance — so the engine's online/offline switch
// keeps an object online when it's near ANY player, not just the host actor.
// Returns host_actor_dist unchanged on a peer / single-player / peerless host,
// so the vanilla switch comparison is byte-for-byte identical when no session is
// active. Thin wrapper over xrr_nearest_peer_dist_sq (per-frame cache; no
// net_Find / no Lua), so it's cheap to call from the scheduled switch check.
float xrr_nearest_actor_distance(const Fvector& obj_pos, float host_actor_dist);

// True when this object id is in the per-frame peer crow set (host-side only).
// An NPC satisfying this is forced to stay an engine "crow" so its per-frame
// UpdateCL — the actual locomotion / animation root-motion integration — runs
// every frame regardless of the host camera frustum. Vanilla only keeps an
// object a full-framerate crow while it's rendered (in the host's view cone) or
// within CROW_RADIUS of the host camera; otherwise UpdateCL drops to the
// distance-scaled schedule rate. That strands a swarm near a remote peer but
// outside the host's view cone at a few Hz of locomotion, so it visibly stutters
// until the host happens to look toward it. This mirrors the CROW_RADIUS proximity
// rule, measured from peers instead of the host camera. False on peer /
// single-player / peerless host (vanilla behaviour preserved).
//
// The set itself is rebuilt once per frame (xrr_crow_set_rebuild, called from
// XrrNetManager::update): every registered NPC is classified against each
// peer's core sphere / view wedge / scope sightline — the same geometry the
// old per-call position test ran, hoisted to one pass so a per-peer cap can
// act on it. For a CWeapon, pass the OWNER's id (the weapon crows with its
// holder). Player-dummy ids are always members while peers exist.
bool xrr_peer_wants_crow_id(u16 id);

// Rebuild / clear the crow set. Host-side, once per frame from
// XrrNetManager::update — rebuild right after refresh_sched_peer_views (the
// set is derived from the same PeerView cache), clear whenever the views are
// cleared. Implemented in xrr_mirror_registry.cpp.
void xrr_crow_set_rebuild();
void xrr_crow_set_clear();

// Perf counter shim (xrr_perf_stats.h): CCustomMonster::shedule_Scale calls
// this when the peer bubble beat the host-camera distance — engine files see
// only this free function, not the stats header.
void xrr_stat_sched_bubble_hit();

// Console cvar "xrr_rpc_stats" (0 = off): when on, inbound + outbound RPC volume
// is accumulated per XrrMsgType and dumped to the log every 5 s. Defined in
// xrr_net_rpc.cpp; off = a per-message branch check only.
extern int g_xrr_rpc_stats;

// Console cvars for the perf probe (docs/plans/perf/70). Defined in
// xrr_perf_probe.cpp, registered in console_commands.cpp.
//   xrr_perf_probe       0/1     — frame-stutter detection + [xrr-frame]/[xrr-stutter]
//   xrr_perf_stutter_ms  0..1000 — absolute stutter threshold ms (0 = relative-only)
// Off = a single cvar compare in xrr_probe_frame() (called from XrrNetManager::update).
extern int g_xrr_perf_probe;
extern int g_xrr_perf_stutter_ms;

// Called from CDestroyablePhysicsObject::Hit / CExplosiveItem::Hit /
// CBreakableObject::Hit / CHangingLamp::Hit when a destroyable world object is
// damaged. Self-gating: returns true ("handled") on a connected peer with an
// active session — the caller must then suppress its local health/break/fuse
// logic (the host owns the object's fate and broadcasts the kill back).
// Returns false on host / solo / no session, in which case the caller runs the
// vanilla path unchanged. A true return does not guarantee the forward was
// sent (non-actor hit sources are dropped) — suppression is unconditional in a
// peer session, matching the original inline call-site guards.
bool xrr_send_peer_destroyable_hit(u16 target_id, const SHit& hit);

// Called from CDestroyablePhysicsObject::Destroy / CBreakableObject::Break /
// CHangingLamp::Hit (on the fatal alive→dead transition) on the host.
// Broadcasts DESTROYABLE_DESTROY to all peers and tracks the destroyed ID.
// No-op on peer or outside a session.
void xrr_on_destroyable_destroyed(u16 object_id, const Fvector& hit_dir);

// Called from CExplosive::OnEvent (GE_GRENADE_EXPLODE) on the host for CExplosiveItem.
// Broadcasts EXPLOSIVE_EXPLODE to all peers and tracks the destroyed ID.
// No-op on peer, outside a session, or for non-CExplosiveItem objects (grenades).
void xrr_on_explosive_exploded(u16 object_id, u16 initiator_id,
                               const Fvector& pos, const Fvector& normal);

// Peer-side bridge: force-destroy/break/explode a world object given its CObject*.
// Implemented in the engine-side .cpp files that have full type definitions.
// Returns true if the object was of the expected type and the action was taken.
class CObject;
bool xrr_is_explosive_item(CObject* obj);
bool xrr_force_destroy_object(CObject* obj, const Fvector& hit_dir);
bool xrr_force_break_object(CObject* obj);
bool xrr_force_explode_object(CObject* obj, u16 initiator_id,
                              const Fvector& pos, const Fvector& normal);
bool xrr_hide_explosive_object(CObject* obj);
bool xrr_force_kill_lamp(CObject* obj);   // CHangingLamp → fHealth=0 + TurnOff

// True while xrr_handle_explosive_explode is executing Explode() on the peer
// (host-broadcast explosion replay). Checked by CExplosive (Explosive.cpp) to
// suppress fragment SendHits and the blast wave — the host already applied
// authoritative damage. False on host / solo / outside the replay window.
bool xrr_is_peer_explosion();

// ── Artifact / detector sync (Artefact.cpp, *Detector.cpp) ──────────────────

// Lifecycle registry hooks — called from CArtefact::net_Spawn / net_Destroy.
// Keeps a host-side set of live artifact IDs so the artifact position tick can
// iterate just artifacts instead of the full object list. No-ops outside a
// session; safe to call on peer (lookup cost is trivial).
void xrr_artifact_register(u16 local_id);
void xrr_artifact_unregister(u16 local_id);

// Reveal sync: called when a local detector reveals an artifact
// (SwitchVisibility(true)). Broadcasts ARTIFACT_REVEAL so the other player
// sees the effect. Keepalive re-arms the remote-reveal window while the
// detector keeps the artifact in range.
void xrr_on_artifact_revealed(u16 local_id);
void xrr_reveal_keepalive(u16 local_id);

// Query: is this artifact currently held visible by a REMOTE player's
// detector? Used by CArtefact::UpdateCLChild to suppress the local 5s
// auto-hide while a peer's detector still pins the artifact revealed.
bool xrr_is_remote_reveal(u16 local_id);

// Detector beep sync: called when the local detector plays a proximity beep.
// Broadcasts DETECTOR_BEEP so nearby players hear a 3D sound at this player's
// avatar. No-op outside an active session.
void xrr_on_detector_beep();

class CInventoryItem;

// Called from CActor::OnItemTake when the player picks up any item.
// Sends PLAYER_ITEM_PICKUP to peers so they can release the matching ground object.
// No-op when there are no active peers.
void xrr_on_actor_item_take(CInventoryItem* item);

// Called from CActor::OnItemDrop when the player physically drops an item.
// Not called for pre-destroy removals (consumed items, quest removals).
// Sends PLAYER_ITEM_DROP to peers so they can spawn the item on their ground.
// No-op when there are no active peers.
void xrr_on_actor_item_drop(CInventoryItem* item);

// Called from CInventory::Eat, right after the Actor()->callback(eUseObject)
// dispatch — the sole engine emitter of the actor_on_item_use script callback.
// The LOCAL actor just consumed an eatable item (Eat gates on
// Actor()->m_inventory == this). Classifies the section by its config "kind"
// field + name and fans the matching torso-use animation (eat/drink/medkit/…)
// out to every peer's proxy of this player. Replaces the Lua actor_on_item_use
// handler (xrr_callbacks.script) and its IsFood/IsTablets/… helpers
// (xrr_core.script). Self-gating: no-op outside an active xrRazom session.
void xrr_on_actor_item_use(pcstr section);

// Called from CWeapon::OnEvent(GE_ADDON_CHANGE) after the weapon's
// m_flagsAddOnState bitfield (scope/silencer/GL) is updated. Safety net
// for hypothetical MP / network-driven addon changes — Anomaly never
// fires GE_ADDON_CHANGE locally in SP, so this is a no-op in practice.
// The actual addon-attach path (CWeaponMagazined::Attach) uses
// xrr_on_weapon_addon_attached below.
void xrr_on_weapon_addon_change(u16 weapon_id, u8 new_state);

// Called from CWeaponMagazined::Attach (and CWeaponMagazinedWGrenade::Attach)
// after a successful addon installation. The engine bitfield (scope/silencer/
// GL) has been set and the consumed addon item has been DestroyObject'd
// from the actor's inventory. Emits two INV_ITEM_OP deltas in one call:
//   - MUTATE(ADDON_STATE) on the weapon → host knows the bit flipped
//   - REMOVE on the consumed item → host drops the now-absorbed addon
// Without this, host's PeerDb keeps the addon as a separate item AND
// the weapon's addon_state stays stale, so post-rejoin restore spawns a
// duplicate weapon + free addon on top of the engine-save state.
// No-op on host or outside an active session.
void xrr_on_weapon_addon_attached(u16 weapon_id, u8 new_addon_state,
                                   u16 consumed_item_id);

// Called from inventory::upgrade::Manager::upgrade_install after a
// successful add_upgrade — but only for fresh installs (loading == false).
// Save loads + XrrItemSnapshot::apply_to call upgrade_install with
// loading == true and must not echo back to host.
// Bridge reads the item's current upgrade list and sends INV_ITEM_OP MUTATE
// with the full vector (idempotent diff applied host-side).
void xrr_on_item_upgrade_installed(u16 item_id);

// Called after CEatableItem::m_iRemainingUses changes — both the engine
// path (CEatableItem::UseBy: player ate / drank / used a medkit) and the
// Lua path (CScriptGameObject::SetRemainingUses: toolkit discharge,
// workshop ingredient consumption). Sends INV_ITEM_OP MUTATE(REMAINING_USES)
// so host's PeerDb tracks consumption immediately instead of waiting on
// the snapshot heartbeat (which masked workshop ghost-toolkit bugs).
// No-op on host or outside an active session.
void xrr_on_remaining_uses_changed(u16 item_id, u8 new_uses);

// Called whenever an actor-owned item's condition changes. Two callers:
//   • CScriptGameObject::SetCondition (Lua) — workshop / field repair jumps,
//     utils_item.degrade, any obj:set_condition(v): discrete = true.
//   • CInventoryItem::ChangeCondition — per-shot / per-hit wear: discrete = false.
// Both feed the same per-item 1%-rate-capped condition MUTATE. Only discrete
// writes additionally schedule a deferred se_object (parts) resync to PeerDb —
// item_parts.set_parts_con runs on the same frame as repair's set_condition, so
// the resync is captured one tick later, after the parts table settles. Bridge
// filters to actor-owned items.
void xrr_on_item_condition_set(u16 item_id, float new_condition, bool discrete);

// Called from CALifeSimulatorBase::release for every alife object about
// to be destroyed. Filters to items in the actor's inventory (walking
// the alife parent chain so attached scopes etc. still resolve to the
// actor through their weapon). Sends INV_ITEM_OP REMOVE so host's
// PeerDb drops the item immediately — alife_release bypasses
// CActor::OnItemDrop, so without this workshop ingredient consumption,
// depleted toolkits, degrade-to-zero, and attached scopes leave ghost
// entries until the snapshot heartbeat catches up.
// No-op on host, outside an active session, or for non-actor items.
void xrr_on_alife_actor_item_release(u16 item_id, u16 parent_id);

// Called from CALifeSimulatorBase::release for every alife object about to be
// destroyed — the TRUE teardown seam (corpse cleanup, scripted despawn /
// release_object, squad-member removal, GE_DESTROY processing), distinct from the
// a-life OFFLINE switch (xrr_on_alife_npc_offline), which keeps the entity. On the
// host this broadcasts ENTITY_RELEASED for CREATURES (stalkers / monsters / crows
// — filtered via se->cast_creature_abstract(), so items / physics / world objects
// are untouched) so each peer GE_DESTROYs the mirror and drops its record, then
// releases the host_id↔uid pair. Takes the CSE_Abstract (not just the id) so the
// creature test works even when the entity is offline (no live CObject to find).
// No-op on peer / outside an active session / for player dummies.
class CSE_Abstract;
void xrr_on_alife_entity_release(CSE_Abstract* se);

// Called from CWeaponMagazined::ReloadMagazine after the magazine fill
// loop + empty-husk check. Emits two INV_ITEM_OP deltas:
//   - MUTATE(AMMO_ELAPSED|AMMO_TYPE) on the weapon — magazine count + loaded
//     ammo type after reload (a reload can switch the type)
//   - MUTATE(COUNT)        on the ammo box — surviving count, if any
// Empty-box drop is handled by the Commit 4 OnItemDrop bridge.
// box_id == 0 means no ammo box was consumed (unlimited / no reload).
void xrr_on_weapon_reload(u16 weapon_id, u16 new_ammo_elapsed, u8 ammo_type,
                          u16 box_id, u16 box_count);

// Called from CWeaponMagazinedWGrenade::LaunchGrenade after the underbarrel round
// is consumed (m_magazine.pop_back + --iAmmoElapsed). The GL fire path bypasses
// CWeaponMagazined::ReloadMagazine, so without this the host's PeerDb keeps the
// stale loaded count and a spent GL "reloads" itself on rejoin. Peer→host only;
// reads the live weapon's canonical GL and emits INV_ITEM_OP MUTATE(GL_GRENADES).
void xrr_on_gl_grenade_change(u16 weapon_id);

// Called from the bottom of CInventory::Slot, CInventory::Belt, and
// CInventory::Ruck after pIItem->m_ItemCurrPlace has been updated.
// Sends INV_ITEM_OP MUTATE(SLOT | PLACE) so host's PeerDb tracks
// equipment moves immediately — PDA into PDA slot, weapon swap between
// slots 1 and 2, artifact onto belt, etc. Without this the post-restore
// equipment layout falls back to wherever items happened to be at the
// last snapshot, which (since the snapshot heartbeat was demoted to
// recovery-only) is the initial join state.
// Bridge filters to actor-owned items via xrr_actor_owned_item.
void xrr_on_actor_item_place_changed(CInventoryItem* item);

class CInventoryOwner;

// Called from CInventoryOwner::OnItemDrop on every inventory detach. On host,
// when a dead stalker's pending-death-drop entry matches the owner, fires the
// corpse-finalize pipeline (create_release_item + actor_on_loot_money +
// xrr_schedule_corpse_broadcast). This replaces the eager-on-eDeath loot
// generation that previously broadcast the corpse snapshot before the active
// weapon had physically left the NPC — the snapshot mismatch was driving the
// peer-side reconcile race that crashed in physics_game.cpp:192.
// Filters: host-only, !just_before_destroy, owner is a non-mirror dead NPC
// already marked pending. No-op otherwise.
void xrr_on_inventory_owner_item_drop(CInventoryOwner* owner,
                                      CInventoryItem* item,
                                      bool just_before_destroy);

class CGameObject;

// Called from CWeaponMagazined::OnShot for every shell a magazined weapon emits
// (the per-shell chokepoint, hit once per ++m_iShotNum in state_Fire). Two paths,
// one source of truth for "a shell was fired":
//   • Local actor (the player): accumulates one shell for the actor-shot flush
//     (XrrNetManager::flush_actor_shots → reliable ACTOR_SHOTS, peer→host→peers /
//     host→all). Runs on host AND peer (each owns its actor).
//   • Host-owned NPC stalker (not the actor, not a peer-proxy avatar/player dummy,
//     not a mirror): accumulates for XrrAiBroadcast::flush_npc_shots → reliable
//     NPC_SHOTS to all peers. Host-only.
// Receivers replay the exact count via fire_mirror_shells. Replaces the lossy
// shot_delta sampling (ALIFE_NPC_STATE_BULK / PLAYER_STATE PLAYER_SHOTS bit).
// No-op outside a session, or for proxies / mirrors / non-stalker non-actor parents.
void xrr_on_weapon_shot(CGameObject* parent);

// Called from CWeapon::SwitchState and CMissile::SwitchState for the LOCAL
// player's own active item (the caller applies the ParentIsLocalActor +
// active-item + allowlist gate, so this fires only for reload / GL-toggle /
// bore / leave-reload transitions on the player's held weapon, or the
// eThrowStart / eThrow edges of a held grenade/bolt — never NPC/mirror/
// peer-avatar items). Fans the state edge out to remote machines' avatars as
// reliable, ordered WPN_STATE_EDGE (send_up_or_fanout: peer→host→peers /
// host→all), carrying vanilla's GE_WPN_STATE_CHANGE 5-byte payload. The vanilla
// same-process GE_WPN_STATE_CHANGE self-echo still drives the sender's own
// OnStateSwitch; this is the extra remote fan-out. No-op outside an active
// session (solo = byte-for-byte vanilla).
void xrr_send_local_weapon_state_edge(u8 S, u8 sub_state, u8 ammo_type,
                                      u8 ammo_elapsed, u8 set_next);

// WPN_STATE_EDGE sub_state sentinel marking a CMissile (grenade/bolt) edge.
// CMissile and CWeapon extend the same base state enum, so their state values
// collide numerically (eThrowStart==eFire, eThrow==eReload); the receiver
// branches on this sentinel FIRST so an edge racing an in-flight item switch is
// dropped instead of misread as the other family's state. Real CWeapon reload
// substates are small (eSubstateReloadBegin..End) — 0xFF can't collide.
constexpr u8 XRR_WSE_SUB_MISSILE = 0xFF;

// Called from CGameObject::net_Spawn after the engine brings the object online.
// On the host, broadcasts ALIFE_ENTITY_ONLINE for stalkers/monsters so peers can
// mirror them. Filters out the actor, peer-proxy stalkers, and proxies with a
// queued initial weapon (those are handled separately).
// No-op on non-host or outside an active session.
void xrr_on_object_net_spawn(CGameObject* obj);

// Called from CInventoryBox::OnEvent when an item is added to a box
// (GE_OWNERSHIP_TAKE / GE_TRADE_BUY). On the host, marks the box for a debounced
// broadcast of its full contents to peers, so runtime item-into-box spawns
// (quest stashes, scripted drops, baked children attaching on box online) reach
// peers without the peer having to open the box and win a materialization race.
// No-op off-host / outside a session / for items already covered by a tracked
// container move (CONTAINER_DELTA).
void xrr_on_box_item_added(u16 box_id, u16 item_id);

// Called from CInventoryBox::OnEvent when an item leaves a box
// (GE_OWNERSHIP_REJECT / GE_TRADE_SELL). On the host, timestamps the box as
// "recently looted" so a pending content-push (xrr_on_box_item_added) defers
// until the box is quiescent — a full-contents broadcast taken mid-take could
// re-spawn an item a peer is in the middle of pulling (CONTAINER_DELTA owns
// takes). No-op off-host / outside a session.
void xrr_on_box_item_removed(u16 box_id);

// Called from CEntityAlive::Die for any dying entity.
// On the host, broadcasts NPC_DIED so peers play death animation + ragdoll
// on the mirror via CEntityAlive::Die. Filters out the actor (handled by its
// own flow). No-op on non-host or outside an active session.
void xrr_on_entity_die(CGameObject* victim);

// Called from CAI_Crow::Die for dying crows (CEntity, not CEntityAlive).
// On host: broadcasts NPC_DIED so peers ragdoll the mirror crow.
// On peer: sends PEER_NPC_KILLED to host if this is a mirror crow.
void xrr_on_crow_die(CGameObject* crow);

// Called from CSoundPlayer::play() after the sound name is resolved and the
// 3D bone position is computed. Broadcasts the NPC sound to all peers so
// mirror entities produce audible voice lines and monster sounds.
// No-op on peer, outside an active session, or when there are no peers.
void xrr_on_npc_sound_play(pcstr sound_name, float x, float y, float z, u16 object_id);

// World item sync hooks — called from server event processing to detect ground
// item state changes. Each hook is a no-op on peer or outside an active session.
void xrr_on_world_item_reject (u16 item_id, u16 parent_id);
void xrr_on_world_item_taken  (u16 item_id);
void xrr_on_world_item_offline(u16 item_id);
void xrr_on_world_item_destroy(u16 item_id);

// Symmetric counterpart to xrr_on_object_net_spawn's online broadcast: the host's
// a-life just switched an NPC / monster / crow OFFLINE (it left every player's
// bubble — see xrr_nearest_actor_distance). Broadcasts ENTITY_RELEASED so each
// peer despawns the mirror instead of leaving it frozen with its state stream
// cut. Player dummies are excluded (proxy teardown owns their lifecycle); items
// go through xrr_on_world_item_offline. No-op on peer / outside an active session.
void xrr_on_alife_npc_offline(u16 id);

// ── AI helicopter sync ──────────────────────────────────────────────────────
// A helicopter (CHelicopter, CEntity) is host-authoritative.  It's a static
// all.spawn object so its alife id is identical on host and peer.  On a peer the
// local helicopter becomes a dumb visual mirror: its transform is streamed from
// the host, its hits are forwarded to the host, and its death/explosion are
// replayed from host-authoritative events.  All hooks are no-ops outside an
// active session.
class CHelicopter;
struct SHit;

// Called at the end of CHelicopter::net_Spawn.  Registers the heli so the host
// broadcaster can find it; on a peer session marks it as a mirror (suppresses
// local sim).  On a peer mirror, also turns the engine sound on (the suppressed
// ph_heli scheme never calls TurnEngineSound(true)).
void xrr_on_heli_spawn(CHelicopter* heli);

// Called from CHelicopter::net_Destroy.  Unregisters the heli.
void xrr_on_heli_destroy(u16 id);

// Returns true when the given heli id is a peer-side mirror (host-authoritative).
// Engine gates (UpdateCL / shedule_Update / Hit / DieHelicopter / ExplodeHelicopter)
// branch on this.  False on host and outside a peer session.
bool xrr_is_mirror_heli(u16 id);

// Peer mirror UpdateCL: fetch the current interpolated pose + the host's combat
// state (whether it has an attack target and where).  The mirror feeds the target
// into its own m_enemy and runs UpdateWeapons so MGun fire-trail / tracers and
// rockets are produced by the heli's own code (local FX + local damage to the
// peer player — same model as mirror NPCs firing their real weapons).
// Returns false until a snapshot has arrived (caller keeps the last XFORM).
// Fmatrix/Fvector are globally available (xrCore math) wherever this header is
// included — same as the Fvector params above.
bool xrr_heli_get_mirror_state(u16 id, Fmatrix& out_xform,
                               bool& out_has_enemy, Fvector& out_enemy_pos,
                               bool& out_flaming);

// Peer mirror UpdateCL: consume a pending host-authoritative lifecycle event for
// this heli, if any.  Returns 0 = none, 1 = death, 2 = explode.  One-shot (the
// pending intent is cleared on read).  The engine drives the actual death/explode
// from inside CHelicopter (visual death + bypass-guarded ExplodeHelicopter).
u8 xrr_heli_consume_lifecycle(u16 id);

// Peer mirror Hit: forward the hit to the host so it damages the authoritative
// heli.  Self-gates to hits whose attacker is the local actor; other hit sources
// on the mirror are dropped by the caller.  No-op on host / outside a session.
void xrr_send_peer_heli_hit(u16 id, const SHit& hit);

// Host: broadcast HELI_LIFECYCLE death / explode for a heli the host owns.
// No-op on peer or outside a session.
void xrr_on_heli_death(CHelicopter* heli, const Fvector& lin_vel, const Fvector& ang_vel);
void xrr_on_heli_explode(CHelicopter* heli);

// Returns true when this machine is the session host (or no session is active).
// False when this machine is a connected peer.
bool xrr_is_host();

// True on a host with at least one connected peer. Distinct from
// xrr_session_active(): a host's session stays active while peerless.
bool xrr_has_active_peers();

struct lua_State;

// Main-thread dispatch pump: drains the inbound RPC queue and runs periodic
// session work. Called once per frame from CActor::UpdateCL with the game's
// Lua state. No-op when no net manager exists.
void xrr_tick(lua_State* L);

// Called from CActor::net_Spawn when the LOCAL player actor spawns
// (M_SPAWN_OBJECT_LOCAL + ASPLAYER). Lets the session re-bind actor-dependent
// state after load / level transition. No-op when no net manager exists.
void xrr_on_local_actor_net_spawned();

// Luabind registration for the xrRazom accessor objects (XrrNet() etc.).
// Called once from script_engine_export.cpp's export_classes.
void xrr_script_register(lua_State* L);

// Called from CALifeUpdateManager::change_level before the vanilla transition
// runs. On a connected peer (outside a host-directed transition) forwards
// PEER_LEVEL_REQUEST to the host and returns true — the caller must abort the
// local transition (the host answers with LOAD_LEVEL). On the host, consumes
// the host-directed flag and broadcasts LOAD_LEVEL to peers, returning false
// so the local transition proceeds. False in solo / no session (no-op).
bool xrr_intercept_level_change(u16 gvid, u32 lvid,
                                const Fvector& pos, const Fvector& angles);

// Join-flow world override: when a pending join target is armed, moves the
// actor's alife start vertex/position to the host-directed level before
// SLS_Default populates the world. Called once from CLevel::net_start2
// (Level_start.cpp). No-op without a pending join.
void xrr_override_actor_level();

// Monster ability enum — occupies the `slot` byte for monsters in the AI_FLAGS
// wire field (monsters don't use inventory slots, so that byte is repurposed).
// Written by the engine-side ability state machines into CBaseMonster::
// xrr_ability (burer.cpp, controller_psy_hit.cpp, bloodsucker_vampire_execute_
// inline.h); encoded by xrr_ai_broadcast, decoded by xrr_mirror_apply.
// Mutually exclusive: a monster runs one special ability at a time.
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
    // Direct SetCurAnim(eAnimThreaten) growl/howl by bloodsucker, dog,
    // pseudodog, flesh — NOT the CControlThreaten com (that's MONSTER_THREATEN_*
    // since 2026-05-26 and never sets eAnimThreaten as cur_anim).  Detected
    // host-side by cur_anim polling; replicated peer-side via
    // set_override_animation(eAnimThreaten).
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
    // CStateMonsterAttackOnRun fires set_override_animation(eAnimAttackOnRun{L|R})
    // from update_attack() when in good_attack_angle + good_attack_dist range.
    // Host's override polled in derive_monster_ability; peer replicates via
    // set_override_animation in apply_monster_ability — same shape as
    // MA_THREATEN_ANIM.
    MA_ATTACK_ON_RUN_L    = 0x12,  // attack-on-run swing leftward
    MA_ATTACK_ON_RUN_R    = 0x13,  // attack-on-run swing rightward
};

// Monster ability effect types (wire-encoded as u8) for the
// MONSTER_ABILITY_EFFECT message — one-shot per-peer / broadcast FX + damage
// companions to the sticky xrr_ability state above.
enum MonsterEffectType : u8
{
    ME_GRAVI_HIT        = 0x01,
    ME_PSY_START        = 0x02,
    ME_PSY_END          = 0x03,
    ME_VAMPIRE_START    = 0x04,
    ME_VAMPIRE_END      = 0x05,
    ME_PSYDOG_AURA_ON   = 0x06,
    ME_PSYDOG_AURA_OFF  = 0x07,
    ME_GRAVI_PREPARE     = 0x08,
    ME_GRAVI_PREPARE_END = 0x09,
    ME_STOMP_HIT         = 0x0A,  // pseudogigant stomp: camera shake + PPE on peer
    ME_POLTER_FLAME      = 0x0B,  // poltergeist flame: create flame particles at position
    ME_POLTER_DEATH      = 0x0C,  // poltergeist death: play death particles at position
    ME_POLTER_DETECT     = 0x0D,  // poltergeist detection: per-peer screen tint factor (param1=0..1)
    ME_CONTROL_HIT       = 0x0E,  // controller melee psy-shock: camera shake + PPE + head sound on peer
    ME_CONTROL_POWER_HIT = 0x0F,  // controller melee stamina drain (param1=stamina_hit); peer applies PowerHit + disarm-on-exhaust
};

// Host → specific peer: send a monster ability effect to the peer owning the
// given proxy. source_host_id is the monster performing the ability (peer uses
// it to look up the mirror for particles/sounds). No-op if proxy_host_id is
// not a registered player dummy.
void xrr_send_monster_ability_effect(u32 proxy_host_id,
                                     u32 source_host_id,
                                     u8  effect_type,
                                     u8  intensity,
                                     float param1,
                                     float dir_x, float dir_y, float dir_z);

// Broadcast a monster ability effect to ALL peers (visual-only, no proxy routing).
void xrr_broadcast_monster_ability_effect(u32 source_host_id,
                                          u8  effect_type,
                                          u8  intensity,
                                          float param1,
                                          float dir_x, float dir_y, float dir_z);

// Shared MONSTER_CONTROL_EDGE sender (host-only).  All mutant control-edge
// broadcasts go through this — the engine-bridge END/GROUND senders below
// delegate to it, and xrr_ai_broadcast.cpp calls it directly for the rising
// edges.  `action` is a MonsterControlEdge code (see xrr_net_rpc.h); `arg`
// carries the jump entry-state / rotation-jump flags and is 0 otherwise.
void xrr_send_monster_control_edge(u16 host_id, u8 action, u8 arg = 0);

// Mutant jump grounding broadcast — host-only.  Called from
// CControlJump::grounding() so peers receive a reliable signal at the exact
// moment vanilla detects ground contact (via ray pick or velocity bounce),
// bypassing ALIFE_NPC_STATE_BULK's distance-throttled unreliable bit which
// frequently misses sub-second ground windows.
void xrr_send_monster_jump_ground(u16 host_id);

// Mutant jump termination broadcast — host-only.  Called from
// CControlJump::stop() so peers can release the mirror's eControlJump capture
// for every termination path (including the ones that bypass grounding —
// velocity bounce while airborne, ground motion invalid, ePrepareSkip with
// no glide).  Without this the mirror parks in the glide loop indefinitely.
void xrr_send_monster_jump_end(u16 host_id);

// Mutant rotation-jump termination broadcast — host-only.  Called from
// CControlRotationJump::notify_end() (single chokepoint replacing the 4
// inline eventRotationJumpEnd notify sites).  Peer calls jc_rot->notify_end()
// so its mirror exits the rotation cycle via the same engine event chain.
void xrr_send_monster_rotation_jump_end(u16 host_id);

// Controller psy-hit termination broadcast — host-only.  Called from
// CControllerPsyHit::deactivate() (single chokepoint for both natural 4-stage
// completion AND every early-exit path: on_event-overflow, on_death,
// on_target_relcase, check_conditions_final).  Peer's END handler triggers
// the mirror's deactivate via the same chain so its 4-stage anim sequence
// exits cleanly and eControlAnimation returns to CControlAnimationBase.
void xrr_send_monster_psy_hit_end(u16 host_id);

// Mutant threaten/stomp termination broadcast — host-only.  Called from
// CControlThreaten::notify_end() (single chokepoint replacing the inline
// eventThreatenEnd notify at the eventAnimationEnd branch).  Peer calls
// notify_end() on its mirror's CControlThreaten so the threaten cycle
// exits via the same engine event chain (eventThreatenEnd → release →
// on_release).
void xrr_send_monster_threaten_end(u16 host_id);

// Physics sync hooks — replicate impulse events bidirectionally and mark
// explosion blast areas for physics tracking. No-op outside an active session.
void xrr_on_phys_impulse(u16 target_id, const Fvector& hit_pos,
                         const Fvector& dir, float impulse, u16 bone_id);
void xrr_mark_phys_explosion(const Fvector& center, float radius);

// Predicate: is this prop's body managed as a peer-side kinematic mirror
// (host-authoritative, replicated via PHYS_STATE_BULK)? Used by
// CPHCollisionDamageReceiver to suppress local collision damage on mirror
// boxes — the host is the only authority for fracture/destruction on these
// props, so local collision damage would just desync. False on host / solo.
bool xrr_is_peer_kinematic_prop(u16 id);

// Returns true when the given NPC (by local id) is interaction-locked by xrRazom
// (another player is talking/trading with it).
bool xrr_npc_is_busy(u16 local_id);

// Peer-side first-trade stock request (CUIGameSP::StartTrade). Returns true
// when a TRADER_STOCK request was just sent — the caller must defer opening
// the trade UI (the stock response reopens it). False on host / solo /
// already-synced NPC / a deferred open already in flight (deltas keep the
// inventory current after the first sync).
bool xrr_trade_request_stock_if_needed(u16 npc_local_id);

// Peer-side container-open hook (CUIGameSP::StartCarBody): request the host's
// authoritative contents of a dead body (is_corpse) or inventory box before
// the loot UI opens. No-op on host / solo / no session.
void xrr_request_container_open(u16 container_local_id, bool is_corpse);

// Called from CUITalkWnd when the talk dialog closes: releases the NPC
// interaction lock. Host: releases + broadcasts NPC unlock; peer: sends the
// unlock for its pending lock (if any). No-op outside an active session.
void xrr_on_talk_dialog_closed(u16 npc_local_id);

// CUIActorMenu trade commit (UIActorMenuTrade.cpp). Gate the capture loop on
// xrr_trade_sync_active(); snapshot each traded item with
// xrr_trade_capture_item BEFORE TransferItems mutates it; after the transfer,
// xrr_trade_commit routes the captured set — host broadcasts TRADE_DELTA to
// peers, peer sends TRADER_BUY/SELL to the host. All no-ops outside a session.
bool xrr_trade_sync_active();
void xrr_trade_capture_item(CInventoryItem* item);
void xrr_trade_commit(bool buying, u16 partner_npc_local_id);

// Called from move_item_from_to (UIActorMenuDeadBodySearch.cpp, Lua-exported
// container transfers) BEFORE the engine trade events are sent: if either
// side is a container, marks item_id so the OnItemDrop / OnItemTake bridge
// callbacks suppress PLAYER_ITEM_DROP / PLAYER_ITEM_PICKUP broadcasts.
void xrr_suppress_if_container(u16 from_id, u16 to_id, u16 item_id);

// Companion, called AFTER the engine events: sends CONTAINER_DELTA to peers
// when either side is a container. No-op outside an active session.
void xrr_notify_container_move(u16 from_id, u16 to_id, u16 item_id);

// Called from CScriptGameObject::TransferItem before the engine trade events:
// marks item_id as in-trade (~2 s window) so pickup/drop broadcasts are
// suppressed for scripted transfers. No-op outside an active session.
void xrr_notify_trade_transfer(u16 from_id, u16 to_id, u16 item_id);

// Map-spot Lua seams (level_script.cpp luabind wrappers) — called BEFORE/AFTER
// the wrapper touches CMapManager so xrRazom replicates PDA spot placement.
// Re-entrancy guarded internally (remote applies don't echo back to the wire);
// no-ops outside an active session. map_remove_object_spot_all is deliberately
// NOT replicated (decision 2026-07-02) — no known co-op consumer.
void xrr_on_lua_spot_added(u16 id, pcstr spot_type, pcstr hint, bool serializable);
void xrr_on_lua_spot_removed(u16 id, pcstr spot_type);

// Called from _give_news (script_game_object_inventory_owner.cpp): queue a
// host→peers GAME_NEWS broadcast, flushed once per tick so the Lua-registered
// news sound is attached regardless of set_sound_play/give_game_news call
// order. No-op on peer / solo / when the news-broadcast toggle is off.
void xrr_queue_game_news(const char* caption, const char* text,
                         const char* texture_name,
                         int delay, int show_time, int type);

// ── NPC talk/trade lock bridge ──────────────────────────────────────────────

enum XrrTalkResult { XRR_TALK_PROCEED, XRR_TALK_BLOCKED, XRR_TALK_REQUEST_SENT };

// Peer: request NPC lock from host. Returns XRR_TALK_REQUEST_SENT if a request
// was sent (caller should defer the dialog), XRR_TALK_BLOCKED if already waiting,
// XRR_TALK_PROCEED if not in a peer session.
XrrTalkResult xrr_talk_peer_request(u16 npc_local_id);

// Host: returns true if the NPC is locked by a peer (caller should block dialog).
bool xrr_talk_host_is_locked(u16 npc_local_id);

// Host: lock the NPC for the host actor and broadcast NPC_LOCK to all peers.
void xrr_talk_host_lock(u16 npc_local_id);

// Peer: release the pending NPC lock (e.g. NPC died before dialog opened).
void xrr_talk_release_pending();

// Returns true when this machine is a connected peer (not host, not solo).
bool xrr_is_peer_session();

// Defined in MainMenu.cpp; called from XrrNetManager::update when the first
// peer joins while the host is sitting in the main menu. Un-pauses the device
// timer only — see the comment at the definition for why g_pGameLevel must
// NOT be re-Add()ed to seqFrame.
void xrr_net_unpause_for_multiplayer();

// True when an xrRazom session is currently active (host or peer).
// Used by engine code to gate xrRazom-specific behavior overrides.
bool xrr_session_active();

// Peer-side a-life invariant: on a connected peer every creature's online/offline
// lifecycle is host-authoritative, so the peer's OWN native creatures (and squad
// groups) must NEVER autonomously switch online — the host streams the mirrors it
// wants visible. Returns true ONLY on a peer, for an id that is neither a known
// host-driven mirror nor a player-dummy proxy; the caller (the alife switch-online
// path) then fails the transition and keeps the entity offline. Returns false on
// host / solo (vanilla path byte-for-byte unchanged), and for mirrors/proxies
// (which are manually onlined + pinned can_switch_online(false), so they never
// reach the autonomous path anyway — this is defence-in-depth). The caller is
// responsible for restricting the check to creature CSEs (cast_creature_abstract)
// and for excluding the local actor; this predicate does not see the CSE type.
bool xrr_peer_blocks_online(u16 id);

// Peer-side level-transition load-screen hold. Returns true while the peer is
// mid host-directed transition and the host's full join bulk (incl. mirror NPC
// spawns) has not yet arrived/applied. Called every frame from
// CGamePersistent::game_loaded(); while true the engine must NOT surface the
// "Press Any Key to Continue" prompt — the load-screen image stays up and the
// world keeps simulating behind it so the bulk applies. Self-disarms (and returns
// false) the moment the bulk is ready. No-op (false) for host / solo / initial
// join. See XrrNetManager::world_sync_ready.
bool xrr_should_hold_load();

// Called from Level_network_messages.cpp before M_LOAD_GAME / M_RELOAD_GAME
// processing begins. Notifies connected peers via LOAD_LEVEL or disconnects
// them via SESSION_RESET if the target save has no data for that peer.
void xrr_on_host_save_load(const char* save_name);

// Broadcast HOST_GAME_SAVED to all peers (called from CCC_ALifeSave after save).
void xrr_broadcast_game_saved(const char* save_name);

// Called from CALifeStorageManager::save after the save file is written.
// Refreshes live proxies' reputation/rank/goodwill into PeerDb, then writes
// the .xrr_peers sidecar next to the save — so the save persists current
// values, not the stale snapshot from the last peer disconnect. No-op when
// not hosting / no manager.
void xrr_on_alife_save(const char* save_name);

// Called from CALifeUpdateManager::load after the world exists (both branches:
// successful save load AND new_game). Counterpart of xrr_on_alife_save — the
// .xrr_peers sidecar is the SINGLE SOURCE OF TRUTH for peer data: PeerDb is
// cleared and (for save loads) re-read from the sidecar here, and is mutated
// on disk only by xrr_on_alife_save at save creation. PeerDb lifetime == world
// lifetime; session start/end must not touch it. No-op without a manager.
void xrr_on_alife_load(const char* game_name, bool loaded_from_save);

// Peer-side: send PEER_LOAD_LAST_SAVE_REQUEST to host (called from CCC_LoadLastSave).
void xrr_send_peer_load_last_save_request();

// Telekinesis sync hooks — called from burer/poltergeist telekinesis code.
// No-op when not hosting or no peers connected.
void xrr_tele_on_activate  (u16 monster_id, u16 object_id, u8 monster_type, float target_height);
void xrr_tele_on_fire_t    (u16 monster_id, u16 object_id,
                             float tx, float ty, float tz, float fire_time);
void xrr_tele_on_deactivate(u16 monster_id);

class CBaseMonster;

// Force-clear m_override_animation on a mirror NPC, bypassing the
// xrr_mirror_anim guard in CControlAnimationBase::clear_override_animation.
// The guard is load-bearing for ability stickiness (Burer shield etc.) so
// we don't relax it globally — this is a focused bypass used by the mirror
// locomotion apply path, which only runs when no ability override is active.
void xrr_force_clear_override_animation(CBaseMonster* bm);

// Called from CScriptGameObject::enable_attachable_item — Lua hits this when
// state_mgr_animation's {a="<section>"} / {d="<section>"} directive fires
// (campfire stalker plays guitar/harmonica, drinks vodka, raises binoculars).
// On host: broadcasts ALIFE_NPC_SCRIPT_ANIM with prop_attach/detach sentinel
// flags so peer's mirror NPC attaches/detaches the same cosmetic visual to its
// hand bone.  Filters: host-only, owner is a stalker NPC (not actor, not
// mirror), valid section.
void xrr_on_npc_prop_attach(u16 owner_id, pcstr section, bool attached);

// Layer-3 NPC script-animation replication. Called from CScriptGameObject::
// play_cycle (script_game_object2.cpp), CStalkerAnimationManager::add_script_
// animation ×2 (stalker_animation_script.cpp) and clear_animations
// (script_game_object3.cpp). Self-gating: host-only, active session only
// (SOLO must not mint uid-map entries), mirrors/dummies filtered inside.
// flags: 0x01 = add-to-queue (vs play_cycle), 0x02 = hand_usage/mix_in,
// 0x04 = use_movement_controller; sentinels 0xFF/0xFE/0xFD are internal.
void xrr_send_npc_script_anim(u16 npc_id, pcstr anim, u8 flags);
void xrr_send_npc_script_anim_clear(u16 npc_id);

// Host-side trader restock capture around CInventoryOwner::buy_supplies
// (CScriptGameObject::buy_supplies): snapshot the trader's pre-restock
// inventory, then schedule the post-restock diff broadcast shortly after.
// Both no-op off-host / outside a session.
void xrr_host_restock_snapshot(u16 npc_id);
void xrr_host_restock_schedule(u16 npc_id);

// Resolve a host_id (peer's authoritative entity id) to the local CObject
// that mirrors / represents it on this machine.  Tries (in order):
//   1. NPC mirror registry (CAI_Stalker / CBaseMonster mirrors)
//   2. Player dummy registry (the remote peer's avatar)
//   3. Identity fallback (Level().Objects.net_Find(host_id))
// Returns nullptr if none resolves.  Used by the mirror-side per-frame aim
// override (CAI_Stalker::UpdateCL) to convert AI_AIM_TARGET host ids into
// live local objects for SetPointLookAngles tracking.
class CObject;
CObject* xrr_resolve_aim_target(u16 host_id);

// ── Player-proxy nameplate render ───────────────────────────────────────────
//
// Draw nameplates over all live peer avatars (icon + nickname +
// distance). Called from CLevel::OnRender immediately after Game().OnRender()
// — the slot is post-physics and pre-RT-swap so the head-bone projection
// matches the same Device.mFullTransform the world was drawn with. Moving
// the call site earlier (before inherited::OnRender) would desync the
// projection from the rendered mesh. No-op when no proxies are live or
// the MCM toggle _G.ShowNames is off.
void xrr_render_nameplates();

// Clear the head-bone-id cache. Called from XrrNetManager::end_session so
// the cache doesn't carry stale entries across session boundaries.
void xrr_nameplates_reset();

// Draw the local connection-health warning (top-center text, severity-colored,
// blinking at the top tier). Same CLevel::OnRender slot as the nameplates.
// No-op when the session is healthy or inactive. State is produced at ~1 Hz by
// xrr::nethealth::evaluate (main tick) and read here through atomics.
void xrr_render_net_health();

// Push the MCM toggle into the render-side atomic. Called from Lua (MCM
// script) on module load and on each settings change. NEVER read Lua from
// inside xrr_render_nameplates — OnRender runs concurrently with the alife
// secondary thread, so direct lua_getglobal from the render path is a race
// on the global lua_State that corrupts unrelated Lua callbacks.
void xrr_nameplates_set_show(bool on);

// ── Co-op ping/tag (PLAYER_TAG; xrr_tag_sync.cpp / xrr_tag_render.cpp) ───────
//
// kXRR_TAG bind pressed (CActor::IR_OnKeyboardPress).  Resolves the crosshair
// target, toggles/places the local tag and broadcasts it.  No-op outside an
// active xrRazom session, so the vanilla key path is unchanged (the action is
// unbound by default anyway).
void xrr_tag_keypress();

// Draw all live tags (icon + tagger nick + distance).  Called from
// CHUDManager::RenderUI next to HitMarker.Render() — CUIStaticItem quads need
// the UI render phase (UIRender geometry + ScreenFrustum), unlike the
// font-only nameplates which can queue from CLevel::OnRender.
void xrr_render_tags();

// ── Co-op text chat (PLAYER_CHAT; xrr_chat.cpp / xrr_chat_render.cpp) ────────
//
// Draw the bottom-left chat overlay (sender nick + message; recent lines fade
// when the input box is closed).  Font-only, queued from CHUDManager::RenderUI
// next to xrr_render_tags.  No-op outside an active xrRazom session.
void xrr_render_chat();

// kXRR_CHAT bind pressed (CActor::IR_OnKeyboardPress).  Opens/closes the Lua
// chat input box (the box itself owns Enter/Esc once shown).  No-op outside an
// active session, so the vanilla key path is unchanged (unbound by default).
void xrr_chat_toggle_input();

