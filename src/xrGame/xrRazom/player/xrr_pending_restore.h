#pragma once
#include "xrr_peer_data.h"
#include "xrCore/_stl_extensions.h"

struct XrrPlayerSyncState;

struct PendingSlotAssignment { xr_string section; u8 slot; u8 place; };

// The peer's LOAD_LEVEL gear bundle between its arrival and the world it is
// for. Every bundle precedes a boot, so the gear is spawned once, at
// world-create; the first live frames apply only what needs the live actor.
class XrrPendingRestore
{
public:
    void set(xr_vector<PeerInventoryItem>&& inv, u32 money, u8 slot = 0);
    void set_quickslots(const xr_string slots[4]);
    // An empty blob is still a delivery (first session). `at`: host game time of
    // the newest store, 0 when unknown.
    void set_mdata(xr_vector<u8>&& blob, u64 at);
    void clear();

    bool has_pending() const;

    // Game-live only.
    void tick(XrrPlayerSyncState& sync_state);

    // Must run while the actor entity is still offline (before SLS_Default), so it
    // comes online carrying the gear through add_online. Consumes the bundle.
    void inject_at_world_create();

private:
    void apply_mdata();
    void apply_money_and_quickslots();
    void try_deferred_equip(XrrPlayerSyncState& sync_state);
    void apply_quickslots();

    xr_vector<PeerInventoryItem> m_inventory;
    u32       m_money{ 0 };
    xr_vector<u8> m_mdata;
    u64       m_mdata_at{ 0 };
    bool      m_mdata_pending{ false };

    u8        m_equip_slot{ 0 };
    int       m_equip_frames{ 0 };
    int       m_settle_frames{ 0 };   // frames spent waiting for the engine's auto-activation to clear
    int       m_holster_frames{ 0 };

    xr_vector<PendingSlotAssignment> m_slot_assignments;
    xr_string m_quickslots[4];
    bool      m_has_quickslots{ false };
};
