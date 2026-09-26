// One row per XrrMsgType; the enum, RPC-stats names and join-flow lookup expand it.
// Rows carry no wire value: their order is hashed into HELLO, so adding or moving
// one is free, but HELLO must stay row 0 and a payload change still needs the
// XRR_PROTOCOL_VERSION bump. jf=1 = drained ahead of the peer's first-update gate.
// No include guard: each include site #defines XRR_MSG and #undefs it.

// IntelliSense parses this file standalone, where XRR_MSG is undefined.
#if defined(__INTELLISENSE__) && !defined(XRR_MSG)
#define XRR_MSG(name, jf, s)
#endif

// Session & lifecycle
XRR_MSG( HELLO,                   0, "HELLO"         )  // protocol version, identity, config fingerprint
XRR_MSG( HELLO_MODS_DIFF,         0, "MODS_DIFF"     )  // host → rejected peer: config manifest, so its log names the mismatch
XRR_MSG( PEER_CHARACTER_SELECT,   0, "PEER_CHAR_SELECT" )  // peer → host: chosen faction, money, loadout
XRR_MSG( SHOW_START,              1, "SHOW_START"    )  // initial join only: set target level + show faction UI
XRR_MSG( LOAD_LEVEL,              1, "LOAD_LEVEL"    )  // host → peer: the destination; a DETACH is this alone
XRR_MSG( WORLD_CREATE,            1, "WORLD_CREATE"  )  // host → peer: everything the world step consumes
XRR_MSG( CLIENT_READY,            0, "CLIENT_READY"  )  // peer → host: world built, ready for the join bulk
XRR_MSG( PEER_LIVE,               0, "PEER_LIVE"     )  // peer → host: gear restore settled; the transition barrier's signal
XRR_MSG( PEER_LEVEL_REQUEST,      0, "PEER_LVL_R"    )  // peer → host: entered a level changer
XRR_MSG( TRANSITION_PENDING,      0, "TRANS_PEND"    )  // any↔any, sub-action: accepted (others fade), or refused after announcing
XRR_MSG( SESSION_RESET,           1, "SESS_RESET"    )
XRR_MSG( PEER_QUICKSAVE_REQUEST,  0, "PEER_QSAVE"    )
XRR_MSG( PEER_LOAD_LAST_SAVE_REQUEST, 0, "PEER_LOAD"     )
XRR_MSG( HOST_GAME_SAVED,         0, "GAME_SAVED"    )
XRR_MSG( PLAYER_NAME_CHANGE,      0, "NAME_CHG"      )  // REQUEST/NOTIFY/REJECT; host-validated, the nick is the PeerDb key

// jf=1: sent at HELLO accept, it must land before SHOW_START builds the world
// whose mods read these values at module load.
XRR_MSG( MCM_AUTHORITY,           1, "MCM_AUTH"      )  // host → peer: an overlay of the host's authored MCM values, never a write

// Join-time bulk & gates
XRR_MSG( ALIFE_ONLINE_BULK,       0, "AL_ONL_BULK"   )  // online stalkers/monsters on the host level
XRR_MSG( JOIN_ACTOR_PSTOR,        1, "JOIN_PSTOR"    )  // essentials allowlist; drains into the peer's actor-state hold
XRR_MSG( JOIN_TASK_BULK,          1, "JOIN_TASK_B"   )  // drains into the peer's actor-state hold when it lands with no world
XRR_MSG( JOIN_MAP_SPOTS,          0, "JOIN_MAP_SP"   )
XRR_MSG( JOIN_STASH_SPOTS,        0, "JOIN_STASH"    )  // hints ride as parts, rebuilt in the peer's locale
XRR_MSG( JOIN_INFO_PORTIONS,      1, "JOIN_INFOP"    )  // drains into the peer's actor-state hold
XRR_MSG( JOIN_INTERACTABLES,      0, "JOIN_INTER"    )  // campfire/door state
XRR_MSG( JOIN_WORLD_ITEMS,        0, "JOIN_W_ITM"    )  // free-standing ground items; links or spawns, never releases
XRR_MSG( JOIN_DESTROYED_OBJECTS,  0, "JOIN_DESTR"    )
XRR_MSG( JOIN_PHYS_OBJECTS,       0, "JOIN_PHYS"     )  // displaced physics objects only
XRR_MSG( JOIN_ARTIFACT_PATHS,     0, "JOIN_ART_P"    )  // path/force data for wild artifacts
XRR_MSG( JOIN_TORRID_ZONES,       0, "JOIN_TORRD"    )  // animator time sync
XRR_MSG( JOIN_EXPLOSIVES_AUTH,    0, "JOIN_EXPL_A"   )  // every explosive prop id the host holds; the peer releases the rest
XRR_MSG( JOIN_ACHIEVEMENTS,       0, "JOIN_ACHV"     )  // applied silently
XRR_MSG( JOIN_ROUTES,             0, "JOIN_ROUTE"    )  // opened_routes flag + discovered pairs
XRR_MSG( JOIN_DIFFICULTY,         0, "JOIN_DIFF"     )
XRR_MSG( JOIN_ENCYCLOPEDIA,       0, "JOIN_ENCY"     )  // applied silently
XRR_MSG( JOIN_SQUAD_REGISTRY,     0, "JOIN_SQD_R"    )  // chunked; a re-join gets SQUAD_REGISTRY deltas

// jf=1: must dispatch ahead of the world step, which applies whatever is stashed by then.
XRR_MSG( JOIN_WORLD_SEED,         1, "JOIN_WSEED"    )  // every parentless runtime world fixture a fresh world build cannot make
XRR_MSG( JOIN_PRE_COMPLETE,       1, "JOIN_PRE_C"    )  // end of Phase A; held with the task bulk so it replays behind it
XRR_MSG( JOIN_BULK_COMPLETE,      0, "JOIN_BULK_C"   )  // the peer's world-ready signal

// World / environment
XRR_MSG( TIME_SYNC,               0, "TIME_SYNC"     )
XRR_MSG( TIME_ADVANCE_REQUEST,    0, "TIME_ADV_REQ"  )  // peer → host: an action's time cost; TIME_SYNC carries it back
XRR_MSG( SLEEP_REQUEST,           0, "SLEEP_REQ"     )  // proximity-gated; the host skips the clock
XRR_MSG( SLEEP_BEGIN,             0, "SLEEP_BEGIN"   )  // fade-out FX only
XRR_MSG( WEATHER_SYNC,            0, "WEATHER_SYNC"  )
XRR_MSG( EMISSION,                0, "EMISSION"      )
XRR_MSG( EMISSION_SYNC_WITH,      0, "EMISSION_SW"   )
XRR_MSG( ANOMALY_ZONES_SYNC,      0, "ANOM_ZONES"    )  // zone layers; per-zone state is ZONE_STATE
XRR_MSG( ZONE_STATE,              0, "ZONE_STATE"    )  // the whole EZoneState per zone, via GE_ZONE_STATE_CHANGE
XRR_MSG( PULSE_ANOMALY,           0, "PULSE_ANOM"    )  // any↔any: a Pulse strike position, replayed locally by every machine
XRR_MSG( WORLD_HUD_TIMER,         0, "HUD_TIMER"     )  // cosmetic: an sr_timer countdown on the HUD
XRR_MSG( WORLD_EFFECTOR,          0, "W_EFFECTR"     )  // cosmetic: a scripted camera/pp/sound effector

// jf=0: the first-update gate lands the apply on the m_data the level load rebuilt.
XRR_MSG( WORLD_MDATA,             0, "WORLD_MDATA"   )  // one manifest key of the world m_data a peer never saves

// Tasks & quests
XRR_MSG( TASK_UPDATE,             0, "TASK_UPDATE"   )
XRR_MSG( TASK_SYNC_WITH,          0, "TASK_SYNC_W"   )
XRR_MSG( FORCED_TASK,             0, "FORCED_TASK"   )
XRR_MSG( QUEST_LIST_REQUEST,      0, "Q_LIST_REQ"    )  // tasks of a locked NPC
XRR_MSG( QUEST_LIST_RESPONSE,     0, "Q_LIST_RSP"    )  // available + ongoing task ids + pstor blob
XRR_MSG( QUEST_ACCEPT,            0, "Q_ACCEPT"      )  // task id + chosen fetch section/count
XRR_MSG( QUEST_SKIP,              0, "Q_SKIP"        )
XRR_MSG( QUEST_REWARD,            0, "Q_REWARD"      )
XRR_MSG( TASK_ENEMY_SPOT,         0, "TASK_ENEMY_SP" )  // the assault "Unknown enemy" spot, 5 s keepalive

// Player sync
XRR_MSG( PLAYER_STATE,            0, "PLAYER_ST"     )  // position/state delta stream
XRR_MSG( PLAYER_EQUIPPED,         0, "PLAYER_EQ"     )  // armor/weapon change
XRR_MSG( WPN_STATE_EDGE,          0, "WPN_EDGE"      )  // any↔any: one SwitchState edge of the local player's held item
XRR_MSG( ACTOR_SHOTS,             0, "ACTOR_SHOTS"   )  // any↔any: exact shell count for the local actor, per tick
XRR_MSG( PLAYER_DIED,             0, "PLAYER_DIE"    )  // the receiver calls Die() on the proxy
XRR_MSG( WOUNDED_STATE,           0, "WOUNDED"       )  // ENTER/EXIT edges + directed RESCUE_REQUEST/RESULT
XRR_MSG( PEER_ACTOR_HIT,          0, "PEER_ACT_H"    )  // peer → host (→ victim peer): PvP/FF
XRR_MSG( PLAYER_GRENADE_THROW,    0, "PLAYER_GR"     )  // host mints, relays to all peers
XRR_MSG( PLAYER_INVENTORY,        0, "PL_INV"        )  // peer → host: full snapshot, recovery + on-demand
XRR_MSG( REQUEST_INVENTORY,       0, "REQ_INV"       )
XRR_MSG( PLAYER_QUICKSLOTS,       0, "PL_QSLOTS"     )  // consumable quickslot assignments, on change

// Reports state the peer's own inventory (ADD, REMOVE, MUTATE); verbs ask the
// host to act (DROP, TAKE, BUY, GIVE, ...).
XRR_MSG( ITEM_INTENT,             0, "ITEM_INTENT"   )  // peer → host, per item: u8 op, then that op's own body
XRR_MSG( MONEY_TRANSFER,          0, "MONEY_XFER"    )  // the sender deducts before sending; host relays or refunds
XRR_MSG( PEER_ANIM,               0, "PEER_ANIM"     )  // item-use / instruments
XRR_MSG( PEER_PUSH,               0, "PEER_PUSH"     )  // push an AFK avatar; walls block
XRR_MSG( PEER_TELEPORT_REQUEST,   0, "TP_REQ"        )  // peer reached a teleport effect
XRR_MSG( TELEPORT_ALL,            0, "TP_ALL"        )  // radius-gated, so teammates follow
XRR_MSG( PLAYER_TAG,              0, "PLAYER_TAG"    )  // PLACE/REMOVE a ping marker on an entity or a spot
XRR_MSG( PLAYER_CHAT,             0, "PLAYER_CHAT"   )  // global: survives level transitions
XRR_MSG( PEER_PROGRESS,           0, "PEER_PROG"     )  // rank + reputation: the peer owns the live value, the host persists it
XRR_MSG( PEER_PROGRESS_DELTA,     0, "PROG_DELTA"    )  // rank/rep the engine cascade granted the peer's proxy
XRR_MSG( PEER_STATS,              0, "PEER_STAT"     )  // game_statistics: peer-authored, host-persisted, SET on restore
XRR_MSG( PEER_CONDITION,          0, "PEER_COND"     )  // hunger/thirst/sleep: peer-authored, host-persisted
XRR_MSG( PEER_VAR,                0, "PEER_VAR"      )  // key→value store, host-persisted and echoed back at respawn

// jf=1: RESTORE and SNAPSHOT_END ride behind LOAD_LEVEL, which reaches the peer
// at the menu; they drain into the actor-state hold.
XRR_MSG( PEER_PSTOR,              1, "PEER_PSTOR"    )  // the peer's own pstor plus its m_data surrogate; sub-action first
XRR_MSG( PEER_DISGUISE,           0, "PEER_DISG"     )  // the peer decides its proxy's community
XRR_MSG( PEER_DISGUISE_INPUT,     0, "DISG_INPUT"    )  // the actor's half of the suspicion formula, ~2 Hz
XRR_MSG( DISGUISE_EXPOSE,         0, "DISG_EXPOSE"   )  // an NPC saw through it; the peer runs the local expose half
XRR_MSG( DISGUISE_SUSPICION,      0, "DISG_SUSP"     )  // highest suspicion, so the vanilla bar reads true
XRR_MSG( DISGUISE_MIRROR,         0, "DISG_MIRROR"   )  // cosmetic: one player's community on every other copy
XRR_MSG( PEER_FACTION_CHANGE,     0, "PEER_FACTION"  )  // TRUE faction; the host persists and applies it
XRR_MSG( HOST_FACTION_SET,        0, "HOST_FACTION"  )  // host-delegated faction task
XRR_MSG( DISGUISE_RESTORE,        0, "DISG_RESTORE"  )  // at respawn: seed the disguise and arm the reporter

// NPC / alife sync
XRR_MSG( ALIFE_ENTITY_ONLINE,     0, "AL_ENT_ONL"    )
XRR_MSG( ENTITY_OFFLINE,          0, "ENT_OFFLINE"   )  // ungated: the mirror goes offline and pins there
XRR_MSG( ENTITY_RELEASED,         0, "ENT_RELEASE"   )  // truly released: not death, not offline
XRR_MSG( ALIFE_NPC_STATE_BULK,    0, "AI_STATE_B"    )  // per-tick delta state
XRR_MSG( ALIFE_NPC_SCRIPT_ANIM,   0, "AI_ANIM"       )  // flags 0xFF/0xFE/0xFD are sentinels
XRR_MSG( ALIFE_NPC_WEAPON_CHANGE, 0, "AI_WEAP_CH"    )
XRR_MSG( GRENADE_THROW,           0, "GRENADE"       )  // NPC throws
XRR_MSG( NPC_DIED,                0, "NPC_DIED"      )  // + killer id, resting spot
XRR_MSG( PEER_NPC_KILLED,         0, "PEER_NPC_K"    )
XRR_MSG( PEER_NPC_HIT,            0, "PEER_NPC_H"    )
XRR_MSG( PEER_NPC_HIT_ECHO,       0, "PEER_NPC_E"    )  // the hit as applied + health after; raises the mirror's eHit
XRR_MSG( PEER_NPC_USE,            0, "PEER_NPC_U"    )  // a live monster's use-object callback, with the peer's proxy as who_use
XRR_MSG( NPC_HIT_PEER,            0, "NPC_HIT_P"     )
XRR_MSG( NPC_SHOTS,               0, "NPC_SHOTS"     )  // exact shell counts per firing NPC, per tick
XRR_MSG( MONSTER_CONTROL_EDGE,    0, "MON_EDGE"      )  // every control-state edge on a mutant mirror
XRR_MSG( STALKER_PLANNER_EDGE,    0, "ST_PLAN"       )  // drives the mirror's torso override
XRR_MSG( NPC_EDGE_BATCH,          0, "NPC_EDGE_B"    )  // per-tick wrapper for the three reliable per-NPC edge messages
XRR_MSG( MONSTER_ABILITY_EFFECT,  0, "MONST_ABIL"    )  // a special attack's effect on the peer's actor
XRR_MSG( SOUND,                   0, "SOUND"         )
XRR_MSG( CORPSE_POSE,             0, "CORPSE_POSE"   )  // ragdoll pose while awake, then one SETTLED frame
XRR_MSG( CORPSE_DRAG,             0, "CORPSE_DRAG"   )  // grab/release; the peer's proxy does the dragging

// NPC interaction (lock / trade / relations)
XRR_MSG( NPC_LOCK,                0, "NPC_LOCK"      )  // exclusive claim on one NPC; purpose (TALK/TRADE) splits the gate
XRR_MSG( NPC_LOCK_RESULT,         0, "NPC_LOCK_R"    )  // grant carries the NPC pstor snapshot
XRR_MSG( NPC_UNLOCK,              0, "NPC_UNLCK"     )
XRR_MSG( NPC_FLAGS,               0, "NPC_FLAGS"     )  // talkable + trader bits a mirror cannot derive
XRR_MSG( RELATION_SYNC,           0, "REL_SYNC"      )  // community goodwill + rep/rank after the cascade
XRR_MSG( PEER_GOODWILL,           0, "PEER_GW"       )  // a goodwill write toward the peer's actor (delta/set, shared/own)
XRR_MSG( COMMUNITY_RELATIONS,     0, "COMM_RELS"     )  // the c2c matrix, full snapshot or one delta
XRR_MSG( NPC_COMMUNITY_CHANGE,    0, "NPC_COMM"      )

// Map / PDA / notifications
XRR_MSG( MAP_SPOT_DELTA,          0, "MAP_SPOT_D"    )  // role/sterrain/stash spot add + remove
XRR_MSG( SQUAD_REGISTRY,          0, "SQUAD_REG"     )  // UPSERT/MOVE/REMOVE deltas; peers draw their own spots
XRR_MSG( GAME_NEWS,               0, "GAME_NEWS"     )  // rebuilt in the peer's locale
XRR_MSG( PEER_SCREEN_MSG,         0, "SCREEN_MSG"    )  // kind + arg; the peer composes the text
XRR_MSG( SCRIPT_EVENT,            0, "SCRIPT_EVT"    )  // any↔any: a named mod event; the host stamps the sender
XRR_MSG( STAT_INCREMENT,          0, "STAT_INC"      )
XRR_MSG( RANKING_REQUEST,         0, "RANK_REQ"      )
XRR_MSG( RANKING_RESPONSE,        0, "RANK_RESP"     )  // opaque Lua blob
XRR_MSG( PDA_INFO,                0, "PDA_INFO"      )
XRR_MSG( PDA_STASH_REVEAL,        0, "PDA_STASH_RV"  )  // from a looted NPC PDA
XRR_MSG( RF_BIND,                 0, "RF_BIND"       )  // RF-receiver frequency tables; the host owns the roll
XRR_MSG( RADIO_CHANNEL_STATE,     0, "RADIO_CH"      )  // one channel-clock transition, keyed by filename

// Containers / world items / world objects / interactables / shared ids
XRR_MSG( INTERACT,                0, "INTERACT"      )  // door/campfire/button activate
XRR_MSG( DOOR_STATE,              0, "DOOR_STATE"    )  // the door's active xr_logic section, not a bool
XRR_MSG( WORLD_OBJECT_SPAWN,      0, "W_OBJ_SPW"     )  // non-item dynamic visual (debris, lamps)
XRR_MSG( WORLD_OBJECT_REMOVE,     0, "W_OBJ_REM"     )
XRR_MSG( PEER_STASH_DEPLOY,       0, "PEER_STASH"    )  // backpack/tent/sleepbag; the host mints + marks
XRR_MSG( DESPAWN_REQUEST,         0, "DESPAWN_REQ"   )
XRR_MSG( WORLD_USE_INTENT,        0, "WORLD_USE"     )  // never relayed: the world half of a named use-verb
XRR_MSG( MUTANT_LOOT,             0, "MUT_LOOT"      )  // REQUEST/STATE/CLOSE/LOOTED: the host rolls mutant parts exactly once
XRR_MSG( ITEM_SPAWN,              0, "ITEM_SPAWN"    )  // free-standing; the peer links or spawns
XRR_MSG( ITEM_MOVE,               0, "ITEM_MOVE"     )  // parent change
XRR_MSG( ITEM_REMOVE,             0, "ITEM_REM"      )  // carries the cause; OFFLINE must never free the id
XRR_MSG( ITEM_STATE,              0, "ITEM_STATE"    )  // field mutation on one item
XRR_MSG( CONTAINER_SNAPSHOT,      0, "CONT_SNAP"     )  // chunked: ONE owner's full contents; FINAL reconciles
XRR_MSG( CONTAINER_OPEN,          0, "CONT_OPEN"     )  // kind picks the host-side prep
XRR_MSG( ID_LEASE_GRANT,          0, "ID_LEASE_G"    )  // refills only; the first lease rides WORLD_CREATE
XRR_MSG( ID_LEASE_REFILL,         0, "ID_LEASE_R"    )  // u16 wanted
XRR_MSG( STATIC_RELEASED,         0, "STATIC_REL"    )  // section-fingerprinted

// jf=1: must run before any join sweep adopts an id still held by a ghost this frees.
XRR_MSG( STATIC_LIVE_SET,         1, "STATIC_SET"    )  // bitset of the host's live spawn ids; the peer frees the ghosts

// Physics / destroyable / artifact / telekinesis
XRR_MSG( PHYS_STATE_BULK,         0, "PHYS_BULK"     )  // unreliable, 10 Hz
XRR_MSG( PHYS_IMPULSE,            0, "PHYS_IMP"      )
XRR_MSG( PEER_DESTROYABLE_HIT,    0, "DESTR_HIT"     )  // destroyable/explosive/breakable object
XRR_MSG( DESTROYABLE_DESTROY,     0, "DESTR_DEST"    )  // CDestroyablePhysicsObject or CBreakableObject
XRR_MSG( EXPLOSIVE_EXPLODE,       0, "EXPL_EXPL"     )
XRR_MSG( PEER_MINE_PLANT,         0, "MINE_PLANT"    )  // trigger + blast stay host-authoritative
XRR_MSG( ARTIFACT_POS,            0, "ART_POS"       )  // unreliable, 5 Hz
XRR_MSG( ARTIFACT_REVEAL,         0, "ART_REVEAL"    )
XRR_MSG( DETECTOR_BEEP,           0, "DET_BEEP"      )  // unreliable
XRR_MSG( TELE_GRAB,               0, "TELE_GRAB"     )
XRR_MSG( TELE_RELEASE,            0, "TELE_RLSE"     )  // released or fired

// AI helicopter: keyed on the shared all.spawn id; only HELI_SPAWN mints.
XRR_MSG( HELI_STATE,              0, "HELI_ST"       )  // unreliable ~18 Hz: pose + combat flags; the peer interpolates and fires
XRR_MSG( HELI_LIFECYCLE,          0, "HELI_LIFE"     )  // DEATH / EXPLODE edge; the peer replays, suppressing its own
XRR_MSG( PEER_HELI_HIT,           0, "HELI_HIT"      )
XRR_MSG( HELI_SPAWN,              0, "HELI_SPWN"     )  // a host-only heli absent from the peer's all.spawn
XRR_MSG( HELI_REMOVE,             0, "HELI_RMV"      )

// Cross-cutting deltas
// jf=1: drains into the actor-state hold in wire order with the gives it interleaves with.
XRR_MSG( INFO_PORTION_DISABLE,    1, "INFOP_DIS"     )  // any↔any; re-broadcast to the others
XRR_MSG( ACHIEVEMENT_EARNED,      0, "ACHV_EARN"     )  // every machine runs its own reward path
XRR_MSG( ROUTE_OPENED,            0, "ROUTE_OPEN"    )
XRR_MSG( ENCYCLOPEDIA_UNLOCKED,   0, "ENCY_UNLCK"    )  // notes notify on arrival, articles apply silently
