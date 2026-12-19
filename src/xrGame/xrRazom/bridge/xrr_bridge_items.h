#pragma once

// Items: inventory, weapons and addons, missiles, artifacts and detectors, containers,
// trade and transfer routing.

class CGameObject;
class CInventoryItem;
class CMissile;
class CWeapon;
class CWeaponMagazined;

// CMissile::Throw by the actor: relays it; true when the caller returns (a peer's fake is destroyed).
bool xrr_missile_relay_actor_throw(CMissile* missile);

void xrr_on_missile_destroy(u16 id);

// Artifact / detector sync

void xrr_artifact_register(u16 id);
void xrr_artifact_unregister(u16 id);

// Call keepalive every tick the local detector keeps the artifact in range.
void xrr_on_artifact_revealed(u16 id);
void xrr_reveal_keepalive(u16 id);

// A remote player's detector pins it revealed: suppress the local auto-hide.
bool xrr_is_remote_reveal(u16 id);

void xrr_on_detector_beep();

void xrr_on_actor_item_take(CInventoryItem* item);

// Physical drops only, not pre-destroy removals (consumed items, quest removals).
// Any CActor's, avatars included, before CInventory::DropItem activates the shell.
void xrr_on_actor_item_drop(CInventoryItem* item);

// A held item the engine destroys while still parented (a thrown grenade): the
// server's reject clears the parent before the release hook can see it.
void xrr_on_actor_item_spent(u16 item_id);

// Call right after the eUseObject callback, for the local actor only.
void xrr_on_actor_item_use(pcstr section);

// A peer's GE_OWNERSHIP_REJECT of its own item: true = swallowed and queued as a DROP
// intent, the host's answer moves it.
bool xrr_route_actor_item_drop(u16 parent_id, u16 item_id);

// An item whose drop awaits the host is not the actor's to use.
bool xrr_actor_item_use_refused(u16 item_id);

// Anomaly never raises GE_ADDON_CHANGE in SP; the real attach path is
// xrr_on_weapon_addon_attached.
void xrr_on_weapon_addon_change(u16 weapon_id, u8 new_state);

// Call after the bitfield is set and the consumed addon is destroyed.
void xrr_on_weapon_addon_attached(u16 weapon_id, u8 new_addon_state,
                                   u16 consumed_item_id);

// Call after the bit is cleared, before the base class spawns the addon back.
void xrr_on_weapon_addon_detached(u16 weapon_id, u8 new_addon_state);

// CWeapon::net_Spawn, once upgrades have set m_scopes: the index of the scope section
// another machine stated while the weapon was not online. Consumes it; false when none
// waits or this list lacks it.
bool xrr_take_pending_scope(CWeapon* weapon, u8& index);

// Fresh installs only (loading == false): a load-time install must not echo.
void xrr_on_item_upgrade_installed(u16 item_id);

// CInventoryItem::send_instance_record, the event path only: the direct write at
// save and net_Destroy is no change of its own.
void xrr_on_item_instance_record_changed(u16 item_id);

// Call after every m_iRemainingUses change, engine and script paths alike.
void xrr_on_remaining_uses_changed(u16 item_id, u8 new_uses);

// discrete = a script set_condition jump; false = per-shot / per-hit wear.
void xrr_on_item_condition_set(u16 item_id, float new_condition, bool discrete);

// Call from the script set_ammo_elapsed / ammo_set_count bindings only: the
// engine's own reloads write the same field every round.
void xrr_on_item_ammo_set(u16 item_id);

// box_id == 0: no ammo box was consumed.
void xrr_on_weapon_reload(u16 weapon_id, u16 new_ammo_elapsed, u8 ammo_type,
                          u16 box_id, u16 box_count);

// Call after the underbarrel round is consumed: GL fire bypasses ReloadMagazine.
void xrr_on_gl_grenade_change(u16 weapon_id);

// Call from CWeapon::FireEnd: shots consume rounds without passing the reload seam.
// Cheap for a weapon the local actor has not fired.
void xrr_on_weapon_fire_end(u16 weapon_id);

// Call after m_ItemCurrPlace is updated.
void xrr_on_actor_item_place_changed(CInventoryItem* item);

// Call once per shell emitted: the only source of mirror fire.
void xrr_on_weapon_shot(CGameObject* parent);

// Local player's own active item only, after the caller's allowlist gate. The
// sender's own OnStateSwitch still runs from vanilla's self-echo.
void xrr_send_local_weapon_state_edge(u8 state, u8 sub_state, u8 ammo_type,
                                      u8 ammo_elapsed, u8 set_next);

// CWeapon::SwitchState after SetNextState: relays the local player's edges it allows.
void xrr_on_weapon_state_switch(CWeapon* weapon, u32 next_state);

// sub_state marking a CMissile edge: CMissile and CWeapon state values collide
// numerically (eThrowStart==eFire, eThrow==eReload). Reload substates never reach 0xFF.
constexpr u8 XRR_WSE_SUB_MISSILE = 0xFF;

void xrr_on_box_item_added(u16 box_id, u16 item_id);

// Call from both mint seams (Process_spawn online, spawn_item offline) with the
// parent the entity was created INTO.
void xrr_on_item_created_in_parent(u16 item_id, u16 parent_id);

void xrr_on_weapon_magazine_unloaded(CGameObject* wpn);

// True = a stock request just went out; the caller must defer the trade UI
// (the response reopens it).
bool xrr_trade_request_stock_if_needed(u16 npc_id);

// Call FIRST, before xrr_trade_request_stock_if_needed. True = do not open the
// trade window (a lock request is in flight, or another player holds the NPC).
bool xrr_trade_acquire_lock(u16 npc_id);

// Call before the loot UI opens.
void xrr_request_container_open(u16 container_id, bool is_corpse);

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
bool xrr_route_container_addon_detach(CWeaponMagazined* wpn, pcstr addon_section);

// Call before the engine trade events.
void xrr_notify_trade_transfer(u16 from_id, u16 to_id, u16 item_id);

// xrr_is_host_owned_entity plus a rate-limited log line for the refused write.
bool xrr_script_ammo_write_refused(u16 id);
