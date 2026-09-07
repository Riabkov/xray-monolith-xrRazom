#pragma once

// Thin bridge between vanilla engine code and xrRazom networking.
// Engine files include only this header — they see no xrRazom internals.

// Called from CInventoryOwner::TransferInfo's synchronous apply when the actor
// acquires a new info portion (via dialog, task completion, or direct Lua
// give_info_portion) — not from the GE_INFO_TRANSFER replay, see the call site.
// No-op when no active session. Originator-skip semantics: peer→host→other peers.
void xrr_on_actor_info_portion(const char* info_id);

// Same site, when the actor loses an info portion (via dialog <disable_info>,
// condlist effect, or Lua disable_info_portion).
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

// As xrr_is_mirror_npc, but stays true after the mirror dies — ask this when the
// question is "does xrRazom own this entity's contents", not "is it alive".
bool xrr_is_mirror_or_corpse(u16 id);

// True while an xrRazom-driven release of this id is still tearing down (this
// frame or the last). An online release goes out as GE_DESTROY, which frees the
// server entity immediately but destroys the CObject a frame later; vanilla's
// alife_storage_manager.server_entity_on_unregister nils se_object[id] with the
// SE, so any binder that reads id-keyed mdata in that window indexes nil.
// Only ever true for ids xrRazom itself released, so solo is untouched.
bool xrr_release_in_flight(u16 id);

// Called from CLevel::net_Stop right after remove_objects() has destroyed every
// live CObject. Drops the mirror + player-dummy id registrations — deferred to
// this point because the two predicates above must keep gating UpdateCL/
// shedule_Update for the whole remaining lifetime of the mirror objects
// (un-gating a live mirror runs its never-driven vanilla brain → CTD during the
// remove_objects update pump). No-op when xrRazom is inactive.
void xrr_on_level_objects_removed();

// Personal-goodwill fallback for player-dummy proxies, from
// RELATION_REGISTRY::GetGoodwill when no explicit from→to entry exists. Quest
// scripts force-set NPC goodwill toward the ACTOR only, with a
// community-cancelling offset baked in, so without this those NPCs stay hostile
// to peer proxies. Fills `goodwill` REBASED, so the proxy's attitude total
// equals the actor's — raw inheritance turns friendly bases hostile. Only for a
// player dummy with no entry of its own. False outside a session.
bool xrr_proxy_goodwill_fallback(u16 from, u16 to, int& goodwill);

// Log-only tracers called from the RELATION_REGISTRY setters with the value about
// to be stored. No-op (and vanilla-silent) unless hosting an active session and
// `to` is a player-dummy proxy — they exist to attribute every host-side goodwill
// write that can turn NPCs hostile to a peer. Implemented in xrr_relation_sync.cpp.
void xrr_debug_goodwill_write(u16 from, u16 to, int goodwill, const char* src);
void xrr_debug_community_goodwill_write(int from_community, u16 to, int goodwill, const char* src);

// Called from RELATION_REGISTRY::SetCommunityRelation with the value about to be
// stored. On the host with peers, broadcasts a COMMUNITY_RELATIONS delta so every
// peer's c2c matrix tracks the host's (quests / goodwill thresholds mutate it, and
// a peer that misses a change computes wrong crosshairs). Skips no-op rewrites;
// no-op on peers (which reach here applying the sync — no echo) and solo.
void xrr_on_community_relation_set(int from, int to, int goodwill);

// Called from CScriptGameObject::SetCharacterCommunity after the swap is applied.
// On the host with peers, broadcasts NPC_COMMUNITY_CHANGE for stalker NPCs — an
// already-spawned mirror keeps its spawn-time community otherwise (the rescued
// agent-quest spy stayed enemy-tinted on every peer) — and re-pushes the NPC's
// personal goodwill. No-op solo / on peers / for player dummies (disguise channel
// owns those) / non-stalkers (the actor's own swaps flow through disguise sync).
void xrr_on_npc_community_change(u16 npc_id, pcstr bare_community);

// Returns true when the given local entity id is a peer-side mirror CORPSE (a
// mirror NPC that has died — no longer xrr_is_mirror_npc, but still in the corpse set).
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
// (actor has bar_arena_spawn_monstr but not yet bar_arena_monstr_ready). The
// arena monster is community-hostile to ALL players; vanilla relies on the
// player being shut behind the arena door during walk-in, but a mobile peer
// proxy gets chased out of the pit and the monster never reaches its waypoint.
// The monster enemy gates suppress proxy acquisition for that window only; once
// the fight starts the proxy is a normal enemy again. False off-host / solo.
bool xrr_arena_walkin_active();

// The friendly-fire / PvP session rule (xrr_friendly_fire console variable).
// Read on the HOST only: it sits on every player→player damage path, so its
// value alone decides whether PvP damage lands. A client's own variable governs
// the sessions it hosts and is inert while it is connected to someone else's.
bool xrr_friendly_fire();

// Returns true when the given entity id is a CTorch we spawned on a player
// proxy via MirrorRegistry::ensure_torch. Used by Lua-binding guards
// (alife release / enable_attachable_item) to protect network-owned torches
// from sr_light's per-tick strip routine.
bool xrr_is_mirror_torch_item(u16 id);


// Called from CMissile::Throw when an NPC's stalker throws a grenade.
// thrower_id is the host stalker's id; grenade_id is the host's m_fake_missile
// id (i.e. the actual flying CGrenade entity), which peers adopt for their own
// mirror so host-authoritative messages about the grenade (PHYS_STATE_BULK,
// TELE_GRAB) resolve by identity.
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

// PvP companion to xrr_send_peer_npc_hit: a peer-side actor hit on a
// player-dummy relays PEER_ACTOR_HIT to the host, tagged with the victim's
// netid. The host gates it on the session FF rule, then applies it to its own
// actor or forwards it to the victim peer. No goodwill cascade — PvP does not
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

// Squared distance from `pos` to the nearest connected peer's avatar, or -1.f
// when there is nothing to add (peer process, single-player, peerless host).
// Reads a per-frame cache, so it is cheap once per scheduled NPC.
// CCustomMonster::shedule_Scale uses it to extend the engine's AI-think throttle
// bubble around every peer, not just the host camera — otherwise NPCs near a
// remote peer decay to a far-schedule rate the broadcast cannot stream smoothly.
float xrr_nearest_peer_dist_sq(const Fvector& pos);

// Per-player a-life online bubble. Given an object's position and the distance
// already computed to the host actor, returns the SMALLER of that and the
// nearest peer-proxy distance, so the online/offline switch keeps an object
// online near ANY player. Returns host_actor_dist unchanged with no session, so
// the vanilla comparison is byte-for-byte identical.
float xrr_nearest_actor_distance(const Fvector& obj_pos, float host_actor_dist);

// True when this object id is in the per-frame peer crow set (host-side only).
// A member stays an engine "crow", so its per-frame UpdateCL — the locomotion /
// root-motion integration — runs every frame. Vanilla keeps that up only while
// the object is rendered or within CROW_RADIUS of the host camera, stranding a
// swarm near a remote peer at a few Hz; this is the same rule measured from
// peers. xrr_crow_set_rebuild refills the set once a frame. For a CWeapon pass
// the OWNER's id; player-dummy ids are always members.
// False on peer / single-player / peerless host.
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

// xrRazom's 16 player-facing configuration values, as console variables. The
// enum, the externs and the appliers console_commands.cpp registers them with
// all live in this one header, which declares no types of its own.
#include "xrr_settings.h"

// Console cvar "xrr_rpc_stats" (0 = off): when on, inbound + outbound RPC volume
// is accumulated per XrrMsgType and dumped to the log every 5 s. Defined in
// xrr_net_rpc.cpp; off = a per-message branch check only.
extern int g_xrr_rpc_stats;

// Console cvar "xrr_pstor_dump_dropped" (0 = off): the actor-pstor ownership
// filter's safety valve. The join emission always logs how many keys the filter
// dropped; with this on it also names them, so a quest broken by a too-tight
// allowlist reads as "key X was dropped" instead of a silent empty functor on
// the peer. Defined in xrr_join_sync.cpp.
extern int g_xrr_pstor_dump_dropped;

// Console command "xrr_spike_move": dev-only spike that drives xrr_move_item
// straight from the console, without waiting for a fact to arrive.
void xrr_spike_move(const char* args);

// Console command "xrr_net_sim <lag_ms> [loss_pct] [reorder_pct] [reorder_ms]"
// — GNS built-in network-condition simulator, per-process, applies live. Empty
// args print the current values; "off" clears. Body in net/xrr_transport.cpp.
void xrr_net_sim_cmd(const char* args);

// Console cvars for the perf probe. Defined in xrr_perf_probe.cpp, registered
// in console_commands.cpp.
//   xrr_perf_probe       0/1     — frame-stutter detection + [xrr-frame]/[xrr-stutter]
//   xrr_perf_stutter_ms  0..1000 — absolute stutter threshold ms (0 = relative-only)
// Off = a single cvar compare in xrr_probe_frame() (called from XrrNetManager::update).
extern int g_xrr_perf_probe;
extern int g_xrr_perf_stutter_ms;

// Console cvar "xrr_player_sync_ms" — the local actor's PLAYER_STATE send
// period. See the cvar block at the top of player/xrr_player_sync.h.
extern int g_xrr_player_sync_ms;

// Called from the Hit() of every destroyable world object class. Self-gating:
// true ("handled") on a connected peer, and the caller must then suppress its
// local health/break/fuse logic — the host owns the object's fate and broadcasts
// the kill back. False on host / solo, caller runs vanilla. A true return does
// NOT mean the forward went out (non-actor hit sources are dropped): suppression
// is unconditional in a peer session.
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
// Peer-side: reports the item to the host as ITEM_INTENT ADD so its PeerDb
// entry carries the item's full state. Nothing about the world item goes out
// from here — a ground pickup is routed as its own intent before this fires.
// No-op on the host / outside an active session.
void xrr_on_actor_item_take(CInventoryItem* item);

// Called from CActor::OnItemDrop when the player physically drops an item.
// Not called for pre-destroy removals (consumed items, quest removals).
// Peer-side: asks the host to put the item on the ground with ITEM_INTENT DROP,
// then states the inventory loss with ITEM_INTENT REMOVE. The transfer /
// container / gift paths take the REMOVE alone.
// No-op on the host / outside an active session.
void xrr_on_actor_item_drop(CInventoryItem* item);

// Called from CInventory::Eat right after the eUseObject callback: the LOCAL
// actor just consumed an eatable (Eat gates on Actor()->m_inventory == this).
// Classifies the section by its config "kind" field + name and fans the matching
// torso-use animation out to every peer's proxy of this player.
// Self-gating: no-op outside an active xrRazom session.
void xrr_on_actor_item_use(pcstr section);

// Called from CWeapon::OnEvent(GE_ADDON_CHANGE) after the weapon's
// m_flagsAddOnState bitfield (scope/silencer/GL) is updated. Safety net
// for hypothetical MP / network-driven addon changes — Anomaly never
// fires GE_ADDON_CHANGE locally in SP, so this is a no-op in practice.
// The actual addon-attach path (CWeaponMagazined::Attach) uses
// xrr_on_weapon_addon_attached below.
void xrr_on_weapon_addon_change(u16 weapon_id, u8 new_state);

// Called from CWeaponMagazined::Attach (and CWeaponMagazinedWGrenade::Attach)
// after a successful addon installation: the bitfield is set and the consumed
// addon has been DestroyObject'd. Emits two ITEM_INTENT deltas —
// MUTATE(ADDON_STATE) on the weapon, REMOVE on the consumed addon. Without both,
// PeerDb keeps the addon as a separate item with a stale addon_state, and a
// rejoin restores a duplicate weapon + free addon.
// No-op on host or outside an active session.
void xrr_on_weapon_addon_attached(u16 weapon_id, u8 new_addon_state,
                                   u16 consumed_item_id);

// Called from CWeaponMagazined::Detach / CWeaponMagazinedWGrenade::Detach after
// the bit has been cleared and before the base class spawns the addon back into
// the owner. Without it the host's ENTITY keeps a stale addon_state — what a
// save serializes and a corpse search shows, though invisible on the held weapon
// since PLAYER_EQUIPPED carries addon_state directly. Only the bitfield: the
// reappearing addon is a CREATION and rides its own channel.
// No-op outside an active session / for non-actor items.
void xrr_on_weapon_addon_detached(u16 weapon_id, u8 new_addon_state);

// Called from inventory::upgrade::Manager::upgrade_install after a
// successful add_upgrade — but only for fresh installs (loading == false).
// Save loads + XrrItemSnapshot::apply_to call upgrade_install with
// loading == true and must not echo back to host.
// Bridge reads the item's current upgrade list and sends ITEM_INTENT MUTATE
// with the full vector (idempotent diff applied host-side).
void xrr_on_item_upgrade_installed(u16 item_id);

// Called after CEatableItem::m_iRemainingUses changes — both the engine
// path (CEatableItem::UseBy: player ate / drank / used a medkit) and the
// Lua path (CScriptGameObject::SetRemainingUses: toolkit discharge,
// workshop ingredient consumption). Sends ITEM_INTENT MUTATE(REMAINING_USES)
// so host's PeerDb tracks consumption immediately instead of waiting on
// the snapshot heartbeat (which masked workshop ghost-toolkit bugs).
// No-op on host or outside an active session.
void xrr_on_remaining_uses_changed(u16 item_id, u8 new_uses);

// Called whenever an actor-owned item's condition changes. Two callers:
//   • CScriptGameObject::SetCondition (Lua) — workshop / field repair jumps,
//     utils_item.degrade, any obj:set_condition(v): discrete = true.
//   • CInventoryItem::ChangeCondition — per-shot / per-hit wear: discrete = false.
// Both feed the same per-item 1%-rate-capped condition MUTATE, and nothing else:
// the item's se_object (parts) table moves on its own seam, the se_save_var wrap
// → xrr_mark_se_object_dirty. Bridge filters to actor-owned items.
void xrr_on_item_condition_set(u16 item_id, float new_condition, bool discrete);

// Called from CALifeSimulatorBase::release for every alife object about to be
// destroyed. Filters to items in the actor's inventory, walking the alife parent
// chain so an attached scope still resolves through its weapon. Sends
// ITEM_INTENT REMOVE: alife_release bypasses CActor::OnItemDrop, so without it
// consumed ingredients, depleted toolkits and degraded items leave ghost PeerDb
// entries. No-op on host, outside an active session, or for non-actor items.
void xrr_on_alife_actor_item_release(u16 item_id, u16 parent_id);

// Called from CALifeSimulatorBase::release for every alife object about to be
// destroyed — the TRUE teardown seam, distinct from the a-life OFFLINE switch
// (xrr_on_alife_npc_offline), which keeps the entity. Host-side, broadcasts
// ENTITY_RELEASED for CREATURES only (cast_creature_abstract, so items / physics
// / world objects are untouched) and each peer GE_DESTROYs its mirror. Takes the
// CSE_Abstract rather than the id so the creature test works while the entity is
// offline. No-op on peer / outside an active session / for player dummies.
class CSE_Abstract;
void xrr_on_alife_entity_release(CSE_Abstract* se);

// Called from CWeaponMagazined::ReloadMagazine after the magazine fill
// loop + empty-husk check. Emits two ITEM_INTENT deltas:
//   - MUTATE(AMMO_ELAPSED|AMMO_TYPE) on the weapon — magazine count + loaded
//     ammo type after reload (a reload can switch the type)
//   - MUTATE(COUNT)        on the ammo box — surviving count, if any
// Empty-box drop is handled by the OnItemDrop bridge.
// box_id == 0 means no ammo box was consumed (unlimited / no reload).
void xrr_on_weapon_reload(u16 weapon_id, u16 new_ammo_elapsed, u8 ammo_type,
                          u16 box_id, u16 box_count);

// Called from CWeaponMagazinedWGrenade::LaunchGrenade after the underbarrel round
// is consumed (m_magazine.pop_back + --iAmmoElapsed). The GL fire path bypasses
// CWeaponMagazined::ReloadMagazine, so without this the host's PeerDb keeps the
// stale loaded count and a spent GL "reloads" itself on rejoin. Peer→host only;
// reads the live weapon's canonical GL and emits ITEM_INTENT MUTATE(GL_GRENADES).
void xrr_on_gl_grenade_change(u16 weapon_id);

// Called from CInventory::Slot / Belt / Ruck after m_ItemCurrPlace is updated.
// Sends ITEM_INTENT MUTATE(SLOT | PLACE) so PeerDb tracks equipment moves at
// once; without it the post-restore layout falls back to the snapshot, and the
// snapshot heartbeat is recovery-only, so that is the initial join state.
// Filters to actor-owned items via xrr_actor_owned_item.
void xrr_on_actor_item_place_changed(CInventoryItem* item);

class CGameObject;

// Called from CWeaponMagazined::OnShot for every shell emitted — the per-shell
// chokepoint, and the one source of truth for "a shell was fired". Accumulates
// for the local actor (ACTOR_SHOTS, on host and peer alike, each owning its own
// actor) or for a host-owned NPC stalker (NPC_SHOTS, host-only); receivers replay
// the exact count via fire_mirror_shells, the only source of mirror fire.
// No-op outside a session, or for proxies / mirrors / non-stalker non-actor parents.
void xrr_on_weapon_shot(CGameObject* parent);

// Called from CWeapon / CMissile SwitchState for the LOCAL player's own active
// item — the caller's ParentIsLocalActor + active-item + allowlist gate keeps
// this to reload / GL-toggle / bore edges and a held grenade's throw edges,
// never NPC / mirror / peer-avatar items. Fans the edge out as reliable ordered
// WPN_STATE_EDGE carrying vanilla's GE_WPN_STATE_CHANGE payload; the vanilla
// same-process self-echo still drives the sender's own OnStateSwitch, so this is
// purely the remote half. No-op outside an active session.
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
// (GE_OWNERSHIP_TAKE / GE_TRADE_BUY). On the host, states the ARRIVAL of that
// exact item to the peers (ITEM_MOVE).
// No-op off-host / outside a session / for arena gear boxes / for items already
// covered by a tracked container move (the ITEM_INTENT PUT arm performs the
// transfer AND receives this hook — one engine event, two code paths on this
// machine).
void xrr_on_box_item_added(u16 box_id, u16 item_id);

// Called from CAI_Stalker::OnEvent (GE_OWNERSHIP_TAKE / GE_TRADE_BUY) after a
// successful take — the add hook corpses never had, and the twin of
// the box hook above. Host-side, CORPSES only: a live stalker's inventory is
// the NPC-inventory channel's business. No-op off-host / outside a session.
void xrr_on_npc_item_added(u16 npc_id, u16 item_id);

// Called from the two engine item-mint seams —
// xrServer::Process_spawn for an online parent, CALifeSimulatorBase::spawn_item
// for an offline one — with the parent the entity was created INTO. On the host
// this states the creation to the peers as ITEM_SPAWN(parent); a free-standing
// creation (parent 0xFFFF) is ignored here and rides the online hook instead.
// No-op off-host / outside a session.
void xrr_on_item_created_in_parent(u16 item_id, u16 parent_id);

// Called from CScriptGameObject::UnloadMagazine / ForceUnloadMagazine after the
// host unloads a weapon through the UI. When the weapon sits in a box/corpse,
// schedules a content broadcast so peers see the emptied weapon + the ammo.
// Boxes are also covered by the ammo-spawn add hook above, but corpses have no
// add hook at all (the rounds can even merge into an existing part-filled ammo
// box, firing no event) — this seam covers both. No-op off-host / outside a
// session / for actor- or NPC-carried weapons.
void xrr_on_weapon_magazine_unloaded(CGameObject* wpn);

// Called from CEntityAlive::Die for any dying entity.
// On the host, broadcasts NPC_DIED so peers play death animation + ragdoll
// on the mirror via CEntityAlive::Die. Filters out the actor (handled by its
// own flow). No-op on non-host or outside an active session.
// killer rides the message so the peer's Die() carries the same attribution the
// host had: everything downstream of the death callback reads it, from
// db.storage.death_by_id to corpse-claim bookkeeping. May be null.
void xrr_on_entity_die(CGameObject* victim, CGameObject* killer);

// Called from CAI_Crow::Die for dying crows (CEntity, not CEntityAlive).
// On host: broadcasts NPC_DIED so peers ragdoll the mirror crow.
// On peer: sends PEER_NPC_KILLED to host if this is a mirror crow.
void xrr_on_crow_die(CGameObject* crow);

// Called from CSoundPlayer::play() after the sound name is resolved and the
// 3D bone position is computed. Broadcasts the NPC sound to all peers so
// mirror entities produce audible voice lines and monster sounds.
// No-op on peer, outside an active session, or when there are no peers.
void xrr_on_npc_sound_play(pcstr sound_name, float x, float y, float z, u16 object_id);

// Called from CZoneCampfire::turn_on_script/turn_off_script — the single choke
// point every campfire toggle funnels through (player matches, NPC schemes,
// smart_terrain mass turn-off, bind_campfire's internal state machine).
// On host: broadcasts INTERACT (type 0) so peers mirror the flame instantly.
// No-op on peer, outside an active session, or when there are no peers.
void xrr_on_campfire_toggle(u16 campfire_id, bool turned_on);

// True on a connected peer inside an active session: zone state is
// host-authoritative there, so the local CCustomZone machine must not GENERATE
// GE_ZONE_STATE_CHANGE — the vanilla-MP-client condition, which Anomaly loses
// because both machines run a local server (OnServer() is true on each). The
// machine itself keeps running: its timers, feel_touch tracking and the
// subclass side effects hung on its suppressed attempts are what make the
// replicated state land complete. False on host / solo.
bool xrr_zone_state_is_remote();

// Called from CCustomZone::OnStateSwitch after m_eZoneState is assigned — the
// single point where zone state actually lands, whichever source produced it
// (the zone's own machine, a script's enable_anomaly, the on/off timer), and
// after the event queue drain, so the broadcast order is the applied order.
// On a host with peers, broadcasts ZONE_STATE {id, state, section crc} when the
// state really changed; identical re-applies (mods re-assert aggressively) cost
// no wire. No-op on peer / solo / peerless host.
void xrr_on_zone_state_switch(CGameObject* zone, u8 old_state, u8 new_state);

// World item sync hooks — from server event processing. No-op on peer or outside
// an active session. `taken` fires BEFORE Process_event_ownership writes the new
// parent, so the destination rides as an argument and a pickup broadcasts
// ITEM_MOVE, not a removal. `destroy` takes the PRE-destroy parent, since the
// engine rejects an inventory item from its holder first and the entity's own
// ID_Parent always reads 0xffff by then — without it a disconnect cascade
// broadcasts one REMOVE per held item through the free-standing arm.
void xrr_on_world_item_reject (u16 item_id, u16 parent_id);
void xrr_on_world_item_taken  (u16 item_id, u16 new_parent);
void xrr_on_world_item_offline(u16 item_id);
void xrr_on_world_item_destroy(u16 item_id, u16 parent_at_destroy);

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

// Mod release version display string (e.g. "1.0"). Canonical constant lives
// in xrr_net_handshake.cpp (XRR_MOD_VERSION), next to the wire-protocol
// version — the two are independent (this one never gates compatibility).
// Used to brand the main-menu/loading-screen version line (string_table.cpp).
pcstr xrr_mod_version();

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

// Menu-time dispatch pump: same drain as xrr_tick, driven from CMainMenu::OnFrame
// while the menu is up and no level is ready. Connecting must not depend on a Lua
// patch installing, and a hidden sub-dialog must not stall it. No-op when no net
// manager exists.
void xrr_menu_tick();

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

// Join-flow gear injection: spawn a peer's pending gear bundle
// as OFFLINE server children of its actor, immediately after the override above
// and BEFORE SLS_Default brings the world online — so the actor materialises
// already carrying its inventory through the engine's own add_online path
// (add_online_impl walks `children`), the same way an NPC gets its loadout.
// No-op without a pending restore, and on host / solo.
void xrr_inject_peer_gear();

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

// Zombie fake-death (knockdown) broadcasts — host-only.  Called from
// CZombie::Hit / fake_death_fall_down after a confirmed ta_activate (BEGIN,
// triple_idx = the chosen anim_triple_death variant so the mirror plays the
// same fall), and from the two ta_pointbreak sites (shedule_Update timer +
// fake_death_stand_up) for END.  Peer replays via the mirror's own triple-
// animation control so eventAnimationEnd drives the twitch/stand-up sequence.
void xrr_send_zombie_fake_death_begin(u16 host_id, u8 triple_idx);
void xrr_send_zombie_fake_death_end(u16 host_id);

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

// Peer-side talk gate for the interaction HINT only (CActor::shedule_Update).
// On a peer, mirrors never run xr_meet, so the vanilla m_bAllowTalk flag stays
// at its default "talkable" — this consults the host-synced NPC_FLAGS
// verdict plus the local enemy-relation check instead. The F-press itself is
// deliberately not gated: the host's NPC_LOCK gate decides per requesting
// peer. True on host / solo / non-mirrors.
bool xrr_npc_talk_allowed(u16 local_id);

// Peer-side first-trade stock request (CUIGameSP::StartTrade). Returns true
// when a stock request (CONTAINER_OPEN kind=Npc) was just sent — the caller
// must defer opening
// the trade UI (the stock response reopens it). False on host / solo /
// already-synced NPC / a deferred open already in flight (deltas keep the
// inventory current after the first sync).
bool xrr_trade_request_stock_if_needed(u16 npc_local_id);

// Companion to the above, called FIRST from the same chokepoint: take the NPC
// interaction lock for a trade that has no dialog behind it (the hideout
// trading computer and every other mod that trades without a conversation —
// the host refuses a stock request from a peer that holds no lock). Returns
// true when the caller must NOT open the trade window: a lock request is in
// flight (its grant re-enters the open) or another player holds the NPC.
// False = go ahead, we already held the lock or just took it. No-op on solo.
bool xrr_trade_acquire_lock(u16 npc_local_id);

// Peer-side container-open hook (CUIGameSP::StartCarBody): request the host's
// authoritative contents of a dead body (is_corpse) or inventory box before
// the loot UI opens. No-op on host / solo / no session.
void xrr_request_container_open(u16 container_local_id, bool is_corpse);

// Called from CUITalkWnd when the talk dialog closes: releases the NPC
// interaction lock. Host: releases + broadcasts NPC unlock; peer: sends the
// unlock for its pending lock (if any). No-op outside an active session.
void xrr_on_talk_dialog_closed(u16 npc_local_id);

// Called from move_item_from_to (UIActorMenuDeadBodySearch.cpp, Lua-exported
// container transfers) BEFORE the engine trade events are sent: if either
// side is a container, marks item_id so the OnItemDrop bridge states the move
// as ITEM_INTENT REMOVE alone, without the DROP that would ground the item.
void xrr_suppress_if_container(u16 from_id, u16 to_id, u16 item_id);

// Companion, called AFTER the engine events: sends the container PUT intent
// when the destination is a container. No-op outside an active session.
void xrr_notify_container_move(u16 from_id, u16 to_id, u16 item_id);

// ── Routing ─────────────────────────────────────────────────────────────────
// Peer-side: an action on a host-owned item is an INTENT — nothing happens
// locally, the host runs the vanilla op, and the answer comes back as a
// dest-self ITEM_MOVE. Called from CScriptGameObject::TransferItem / TakeItem
// BEFORE the engine trade events. True = consumed (sent, or deliberately
// swallowed for a duplicate click or a dying object) and the caller must return
// without running its local events. False = act locally.
bool xrr_route_transfer_item(u16 from_id, u16 to_id, u16 item_id);

// The ground twin, called from game_cl_GameState::SendPickUpEvent after the
// vanilla feel_touch_deny (which is the RTT cover, exactly vanilla MP's
// model). Same contract as above.
bool xrr_route_ground_pickup(u16 who_id, u16 what_id);

// Called from CScriptGameObject::TransferItem before the engine trade events:
// marks item_id as in-trade (~2 s window) so the DROP intent is suppressed for
// scripted transfers. No-op outside an active session.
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

// Called from CStringTable::translate (string_table.cpp) on every successful
// lookup: journals (id → raw translated template) so a queued GAME_NEWS can be
// decompiled into string-table refs and rebuilt in each peer's locale
// (sync/xrr_news_i18n). No-op unless hosting with active peers.
void xrr_note_translation(const shared_str& str_id, const shared_str& value);

// Called from TranslateName (xrServer_Objects_ALife_Monsters.cpp): records
// (translated display name → raw name key, i.e. a string ID or "first:lname"
// pair) into a persistent map. NPC names translate at LOAD time — long before
// any news composes — so they need this map rather than the recent-translation
// ring. Lets GAME_NEWS sender names / name args rebuild per-locale via the
// receiver's own TranslateName (sync/xrr_news_i18n).
void xrr_note_name_translation(const char* raw_key, const char* translated);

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

// Shared-ID-space telemetry (core/xrr_id_space.cpp): called from the
// engine's fresh-mint sites (spawn_item / spawn-registry create / Process_spawn)
// right after PerformIDgen(0xffff) hands out a new ID. Counts + attributes
// peer-session mints to size the host-leased ID pool; immediate no-op outside
// a peer session, so solo/host behaviour is unchanged.
void xrr_note_fresh_id_mint(u16 id, const char* section);

// Shared-ID-space lease draw (core/xrr_id_space.cpp): pop one host-leased ID on a
// connected peer during a live session. 0xffff = inactive/dry, caller falls
// through to the vanilla fresh mint. Called from xrServer::PerformIDgen (bare
// declaration there — this header is too heavy for xrServer.h).
u16 xrr_lease_draw();

// Client-side alife-spawn gate (alife_simulator_script.cpp). While armed in a
// peer session, Lua-facing alife():create / alife():register is blocked — the
// host owns world spawning. Actor-parented spawns (id_parent == 0) are exempt at
// the binding: the peer owns its own inventory, and itms_manager spawns straight
// into the actor. Armed from xrr_patch_client.apply; the bypass is a scoped
// allow-window for legitimate non-actor peer-side spawns (workshop craft).
// Ungated Lua alias: alife():xrr_create_direct(...). Solo and host untouched.
bool xrr_client_alife_create_blocked(const char* what);
void xrr_set_client_alife_create_gate(bool armed);
void xrr_set_client_alife_create_bypass(bool allow);

// Peer-side release/destroy gate (sync/xrr_entity_release.cpp) — the create
// gate's ownership rule on the teardown side. In a peer session a Lua-facing
// release of a host-owned entity is a logged no-op; the host's own teardown
// comes back as ENTITY_RELEASED / STATIC_RELEASED. Ownership is decided per
// ID_Parent — the table, and why parentage alone cannot settle the parentless
// case, are in docs/xrr_sync_reference.md, "Peer release-gate ownership".
// Gate the luabind THUNKS, never the C++ symbols: xrr_release_entity's engine
// callers are host-directed applies that must always run.
bool xrr_peer_release_blocked_se(CSE_Abstract* se, const char* what);
bool xrr_peer_release_blocked(u16 id, const char* what);

// The same rule, silent, by id. For the two Lua sites that must decide BEFORE
// they touch local bookkeeping (_G.alife_release's alife_record, the
// safe_release_manager queue, whose offline-switch arm destroys a mirror before
// any release verb runs). Lua name: xrr_is_host_owned(id).
bool xrr_is_host_owned_entity(u16 id);

// Defined in MainMenu.cpp; called from XrrNetManager::update when the first
// peer joins while the host is sitting in the main menu. Un-pauses the device
// timer only — see the comment at the definition for why g_pGameLevel must
// NOT be re-Add()ed to seqFrame.
void xrr_net_unpause_for_multiplayer();

// True when an xrRazom session is currently active (host or peer).
// Used by engine code to gate xrRazom-specific behavior overrides.
bool xrr_session_active();

// Peer-side a-life invariant: every creature's online/offline lifecycle is
// host-authoritative, so a peer's OWN native creatures must NEVER autonomously
// switch online — the host streams the mirrors it wants visible. True only on a
// peer, for an id that is neither a host-driven mirror nor a player-dummy proxy;
// the switch-online path then fails the transition. False on host / solo, and
// for mirrors/proxies (already pinned can_switch_online(false), so this is
// defence-in-depth). The caller restricts this to creature CSEs and excludes the
// local actor — the predicate does not see the CSE type.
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

// Readiness barrier in front of the same seam: returns true when the host must
// refuse this save load because a peer is still loading into the current world
// (it would strand that peer on the world the host just discarded). The host is
// told to retry via a screen tip; nothing is queued. Always false — with no side
// effect — outside a live host session, so the baseline path is unchanged.
bool xrr_block_host_save_load();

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

// Peer-side: send PEER_QUICKSAVE_REQUEST to host (called from CCC_ALifeSave). The
// `save` command is the single point every save path reaches after the whole
// on_before_save_input chain ran and allowed it, so the peer's own mod gates hold.
void xrr_send_peer_quicksave_request();

// Host delegated-load main-menu suppression. A peer-delegated load_last_save
// resets the host Lua VM over ~seconds; if the (dead) host opens its main menu
// mid-load (Space -> CMainMenu::Activate), the scripted page is created against
// the doomed VM, freed by the reset, and left dangling in the menu's input
// stack -> the game_loaded intro sequencer walks into it and crashes. While the
// block is armed, CMainMenu::Activate(true) is a no-op on the host (close still
// runs). Armed in the RPC handler, cleared in CGamePersistent::game_loaded; a
// time deadline auto-expires it if a load never completes. See xrr_net_manager.cpp.
void xrr_arm_host_menu_block();
void xrr_clear_host_menu_block();
bool xrr_host_menu_blocked();

// Host-services-peer-dialog window. When a peer talks to an NPC the host runs
// the vanilla task generation on its behalf while its OWN actor is not in a
// dialog. xrr_patch_quests shims mob_trade.GetTalkingNpc() to the peer's NPC,
// but the vanilla generators guard on db.actor:is_talking() BEFORE calling it
// and abort, leaving the task's pstor var unwritten and its title functor empty.
// While armed, IsTalking() reports true so the guard agrees with the shim it
// guards. Set/cleared from Lua alongside temp_npc_entry; the window is one
// synchronous RPC handler and never spans a frame.
void xrr_set_peer_dialog_active(bool on);
bool xrr_peer_dialog_active();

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
// (SOLO must not broadcast), mirrors/dummies filtered inside.
// flags: 0x01 = add-to-queue (vs play_cycle), 0x02 = hand_usage/mix_in,
// 0x04 = use_movement_controller; sentinels 0xFF/0xFE/0xFD are internal.
void xrr_send_npc_script_anim(u16 npc_id, pcstr anim, u8 flags);
void xrr_send_npc_script_anim_clear(u16 npc_id);

// Host-side trader restock hook, after CInventoryOwner::buy_supplies
// (CScriptGameObject::buy_supplies). A restock REPLACES the stock — the
// purchase list destroys the old ruck before spawning the new one — so peers are
// resynced with a full corrective stock send a moment later, once the spawns
// have materialized and the destroys have drained. No-ops off-host / outside a
// session.
void xrr_host_restock_schedule(u16 npc_id);

// Resolve a host_id (peer's authoritative entity id) to the local CObject
// that mirrors / represents it on this machine.  A plain net_Find: NPC mirrors
// and peer avatars both wear the host's id.  The one exception is
// XRR_AIM_TARGET_SELF, which the host substitutes per receiver for that peer's
// own avatar (it has no local mirror) and which maps to Actor().
// Returns nullptr if nothing wears the id.  Used by the mirror-side per-frame
// aim override (CAI_Stalker::UpdateCL) to convert AI_AIM_TARGET host ids into
// live local objects for SetPointLookAngles tracking.
class CObject;
CObject* xrr_resolve_aim_target(u16 host_id);

// ── Player-proxy nameplate render ───────────────────────────────────────────
//
// Draw nameplates over all live peer avatars (icon + nickname + distance). From
// CLevel::OnRender immediately after Game().OnRender() — post-physics and
// pre-RT-swap, so the head-bone projection matches the same Device.mFullTransform
// the world was drawn with; calling earlier desyncs it from the rendered mesh.
// No-op when no proxies are live or xrr_show_names is off.
void xrr_render_nameplates();

// Clear the head-bone-id cache. Called from XrrNetManager::end_session so
// the cache doesn't carry stale entries across session boundaries.
void xrr_nameplates_reset();

// Draw the local connection-health warning (top-center text, severity-colored,
// blinking at the top tier). Same CLevel::OnRender slot as the nameplates.
// No-op when the session is healthy or inactive. State is produced at ~1 Hz by
// xrr::nethealth::evaluate (main tick) and read here through atomics.
void xrr_render_net_health();

// Push xrr_show_names into the render-side atomic (xrr_settings.cpp, on the
// change edge and once at manager construction). NEVER read the setting from
// inside xrr_render_nameplates — OnRender runs concurrently with the alife
// secondary thread, so the render path gets an atomic snapshot, not a live read.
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

// ── Wounded / rescue-teammate (sync/xrr_wounded.cpp) ────────────────────────
//
// Owner-authoritative wounded state for the LOCAL player. Every seam below is
// inert (early-out / 1.0 scale / nullptr) unless the feature is armed — a
// co-op session with ≥ 2 connected players, or the xrr_wounded_debug solo
// gate — so vanilla behaviour is byte-for-byte unchanged.

class CActor;

// Health written straight into the condition (a script's set_health_ex /
// obj.health) stages no m_fDeltaHealth, so the last-chance clamp and the
// falling edge below both miss it; this catches the drop against the value the
// pipeline itself last left. Sits at the TOP of CActorCondition::UpdateCondition
// ahead of its godmode / g_Alive early-outs, because a lethal write leaves
// g_Alive() false and both callers (CEntityAlive::shedule_Update, CEntity::Hit)
// run their death check the moment UpdateCondition returns.
void xrr_wounded_on_external_health(CActor* actor);

// Seam wrapped around inherited::UpdateCondition() in
// CActorCondition::UpdateCondition — the one tick that sees applied health.
// Runs the whole owner state machine: idempotently (dis)arms the engine's
// dormant last-chance clamp (killing_hit_treshold / last_chance_health /
// invulnerable_time, all 0.0 in Anomaly's ltx), detects the falling-edge
// wounded entry, and the self-recovery / session-gate exits.
void xrr_wounded_on_condition_update(CActor* actor, float prev_health, float new_health);

// Seam wrapped around inherited::ConditionHit in CActorCondition::ConditionHit:
// scales the staged m_fDeltaHealth increment (NOT the config-shared
// m_fHealthHitPart) while the local player is wounded. No-op otherwise.
void xrr_wounded_scale_staged_hit(CActor* actor, float delta_before, float& delta_staged);

// A hit reached the local player. Sits in CActor::Hit at the before-hit script
// callback — the last point EVERY hit is still visible, since a mod may veto
// the engine hit there and never reach ConditionHit above. It exists so
// xrr_wounded_on_external_health can tell a script's damage write apart from a
// script's lethal latch: both are absolute writes, only one has a hit behind it.
void xrr_wounded_note_hit(CActor* actor);

// Bleeding rate for CEntityCondition::UpdateHealth — the wounded player's bleed
// ticks at the same reduced scale as hits AND is capped so the downed HP budget
// always covers the rescue window. `bleeding_speed` is this tick's health cost,
// `dt` its game-second span. No-op for everyone else / inactive.
void xrr_wounded_clamp_bleed(CObject* obj, float dt, float& bleeding_speed);

// The full-body clip xrRazom wants on this actor for g_SetAnimation's M_full
// override — the wounded crawl (local player's third-person body and peer
// avatars alike) or, for the local player only, the rescuer gesture while a
// rescue hold is running. The two are mutually exclusive: a wounded player
// cannot rescue. Resolved per call from xrRazom's own state rather than a flag
// cached on the actor, so avatar spawn order cannot race it.
// nullptr → vanilla per-part selection runs untouched.
pcstr xrr_wounded_full_body_clip(CActor* actor, u32 mstate);

// Crawl accel factor for Actor_Movement's scale block (applied only when
// m_xrr_wounded is set, so the call itself is gated at the site).
float xrr_wounded_move_scale();

// True while THIS actor is the local player running a rescue hold — pins them
// in place for its duration through CActor::CanMove, the same seam IsTalking()
// uses. False for everyone else, always false outside a hold.
bool xrr_wounded_rescue_locks_move(CActor* actor);

// Console command "xrr_wounded_debug <on|off|enter|exit>" — solo test gate +
// forced enter/exit (registered in console_commands.cpp).
void xrr_wounded_debug_cmd(const char* args);

// Draw the wounded own-screen hint + the rescuer's hold-to-rescue prompt and
// progress ring. Called from CHUDManager::RenderUI next to xrr_render_tags.
// No-op when neither applies.
void xrr_render_wounded();

// Release the ring quads (session teardown, beside xrr_tag_render_destroy).
void xrr_wounded_render_destroy();

// Called from CUIMessageBox::InitMessageBox before it loads the box-template
// XML. Vanilla always loads "message_box.xml", which is also the conventional
// place UI mods add their own dialogs — and a loose gamedata install has no
// per-file layering, so the last copy on disk wins the WHOLE file and every
// other mod's boxes vanish. For xrRazom's own "msg_box_xrr_" templates this
// returns a uniquely-named xrRazom file instead, so nothing has to vendor
// vanilla's. Unchanged for every other template.
LPCSTR xrr_message_box_xml_file(LPCSTR box_template);

// ── Time authority (net/xrr_time_authority.cpp) ─────────────────────────────
// change_game_time is the one funnel every Lua clock jump goes through; the
// hooks below make it the chokepoint: host owns the clock, peer jumps no-op.

// RAII: lets the peer's one authorized apply (handle_time_sync → Lua
// OnTimeChanged, which still sets the time factor) through the chokepoint. The
// clock jump itself does not pass here — it goes straight to
// xrr_apply_clock_delta_ms. Save/restore, nesting-safe.
class XrrTimeSyncApplyGuard
{
public:
    XrrTimeSyncApplyGuard();
    ~XrrTimeSyncApplyGuard();
private:
    bool m_prev;
};

// Before the vanilla apply: true (block) on a connected peer — a peer ahead
// of the host can never be pulled back. Never blocks solo, the host, or the
// peer's guarded apply.
bool xrr_time_advance_blocked(u32 days, u32 hours, u32 mins);

// Scoped forwarding: while armed, a peer's next blocked jump is sent to the
// host as TIME_ADVANCE_REQUEST with this reason instead of dropped. Armed by
// xrr_patch_fasttravel and xrr_patch_wait around the call that costs time.
// Inert on host/solo. Always disarm after the call.
void xrr_time_advance_arm(u8 reason);
void xrr_time_advance_disarm();

// After the vanilla apply: host with peers broadcasts TIME_SYNC.
void xrr_on_engine_time_advanced();

// The clock jump itself, millisecond-precise: the two calls vanilla
// change_game_time makes, without its floor to whole minutes. That floor is why
// the peer's TIME_SYNC correction could never close a sub-minute gap — the Lua
// binding takes days/hours/mins and has no seconds parameter at all, so every
// residual under 60 game-seconds became change_game_time(0,0,0). Both the peer's
// authorized apply and the host's TIME_ADVANCE_REQUEST apply go through here.
void xrr_apply_clock_delta_ms(u64 delta_ms);

// Host apply for TIME_ADVANCE_REQUEST: validate + debounce, jump, broadcast.
// True when applied (caller then fires the Lua OnTimeAdvanced latches).
bool xrr_time_advance_host_apply(u32 sender_conn, u16 minutes, u8 reason);

// Session teardown: the arm latch and the debounce ledger must not survive
// into the next session (DLL statics outlive the script VM).
void xrr_time_authority_reset();

// The clock's rate is host-owned like the clock itself: set_time_factor is
// chokepointed the same way as change_game_time (surge/psi tf swings replicate
// via TIME_SYNC's tf field instead of running locally on the peer).

// Before the vanilla apply: true (block) on a connected peer, except the
// guarded TIME_SYNC apply. Never blocks solo or host.
bool xrr_time_factor_blocked(float tf);

// After the vanilla apply: host with peers broadcasts TIME_SYNC when the
// factor actually changed (prev = value before the apply).
void xrr_on_engine_time_factor_changed(float prev);

// Engine slow-mo (console time_factor / freeze_time → Device.time_factor) is
// disabled while a session is active; restoring to 1.0 always passes.
bool xrr_device_time_factor_blocked(float requested);

// Load-time source rewrites from $game_config$\xrr_rewrites\*.ltx (mod literals
// such as `id() == 0` → XrrIsPlayerId). Both are no-ops without that folder.
// CScriptStorage::do_file: true with the rewritten *.script source in `out`.
#include <string>
struct lua_State;
bool xrr_rewrite_script_source(const char* ns_name, const char* src, size_t len, std::string& out);
// CScriptStorage::reinit, after the package library opens: installs the
// package.loaders searcher that rewrites `require`d packages the same way.
void xrr_install_lua_rewrite_searcher(lua_State* L);

