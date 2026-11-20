// One row per XrrMsgType: XRR_MSG(name, jf, dir, short name). The enum, RPC-stats names,
// join-flow and direction lookups expand it. Rows carry no wire value: their order, jf and
// dir are hashed into HELLO, so adding or moving one is free, but HELLO must stay row 0 and
// a payload change still needs the XRR_PROTOCOL_VERSION bump. jf=1 = drained ahead of the
// peer's first-update gate. dir = UP (peer → host), DOWN (host → peer) or ANY.
// No include guard: each include site #defines XRR_MSG and #undefs it.

// IntelliSense parses this file standalone, where XRR_MSG is undefined.
#if defined(__INTELLISENSE__) && !defined(XRR_MSG)
#define XRR_MSG(name, jf, dir, short_name)
#endif

// Session & lifecycle
XRR_MSG( HELLO,                   0, UP,   "HELLO"         )  // protocol version, identity, config fingerprint
XRR_MSG( HELLO_MODS_DIFF,         0, DOWN, "MODS_DIFF"     )  // host → rejected peer: config manifest, so its log names the mismatch
XRR_MSG( PEER_CHARACTER_SELECT,   0, UP,   "PEER_CHAR_SELECT" )  // peer → host: chosen faction, money, loadout
XRR_MSG( SHOW_START,              1, DOWN, "SHOW_START"    )  // initial join only: set target level + show faction UI
XRR_MSG( LOAD_LEVEL,              1, DOWN, "LOAD_LEVEL"    )  // host → peer: the destination; a DETACH is this alone
XRR_MSG( WORLD_CREATE,            1, DOWN, "WORLD_CREATE"  )  // host → peer: everything the world step consumes
XRR_MSG( CLIENT_READY,            0, UP,   "CLIENT_READY"  )  // peer → host: world built, ready for the join bulk
XRR_MSG( PEER_LIVE,               0, UP,   "PEER_LIVE"     )  // peer → host: gear restore settled; the transition barrier's signal
XRR_MSG( PEER_LEVEL_REQUEST,      0, UP,   "PEER_LVL_R"    )  // peer → host: entered a level changer
XRR_MSG( TRANSITION_PENDING,      0, ANY,  "TRANS_PEND"    )  // any↔any, sub-action: accepted (others fade), or refused after announcing
XRR_MSG( SESSION_RESET,           1, DOWN, "SESS_RESET"    )
XRR_MSG( PEER_QUICKSAVE_REQUEST,  0, UP,   "PEER_QSAVE"    )
XRR_MSG( PEER_LOAD_LAST_SAVE_REQUEST, 0, UP,   "PEER_LOAD"     )
XRR_MSG( HOST_GAME_SAVED,         0, DOWN, "GAME_SAVED"    )
XRR_MSG( PLAYER_NAME_CHANGE,      0, ANY,  "NAME_CHG"      )  // REQUEST/NOTIFY/REJECT; host-validated, the nick is the PeerDb key
XRR_MSG( PLAYER_ROSTER,           0, DOWN, "ROSTER"        )  // host → all on each join: every player's netid + palette index

// jf=1: sent at HELLO accept, it must land before SHOW_START builds the world
// whose mods read these values at module load.
XRR_MSG( MCM_AUTHORITY,           1, DOWN, "MCM_AUTH"      )  // host → peer: an overlay of the host's authored MCM values, never a write

// Join-time bulk & gates
XRR_MSG( ALIFE_ONLINE_BULK,       0, DOWN, "AL_ONL_BULK"   )  // online stalkers/monsters on the host level
XRR_MSG( JOIN_ACTOR_PSTOR,        1, DOWN, "JOIN_PSTOR"    )  // essentials allowlist; drains into the peer's actor-state hold
XRR_MSG( JOIN_TASK_BULK,          1, DOWN, "JOIN_TASK_B"   )  // drains into the peer's actor-state hold when it lands with no world
XRR_MSG( JOIN_MAP_SPOTS,          0, DOWN, "JOIN_MAP_SP"   )
XRR_MSG( JOIN_STASH_SPOTS,        0, DOWN, "JOIN_STASH"    )  // hints ride as parts, rebuilt in the peer's locale
XRR_MSG( JOIN_INFO_PORTIONS,      1, ANY,  "JOIN_INFOP"    )  // drains into the peer's actor-state hold
XRR_MSG( JOIN_INTERACTABLES,      0, DOWN, "JOIN_INTER"    )  // campfire state
XRR_MSG( JOIN_DESTROYED_OBJECTS,  0, DOWN, "JOIN_DESTR"    )
XRR_MSG( JOIN_ARTIFACT_PATHS,     0, DOWN, "JOIN_ART_P"    )  // path/force data for wild artifacts
XRR_MSG( JOIN_TORRID_ZONES,       0, DOWN, "JOIN_TORRD"    )  // animator time sync
XRR_MSG( JOIN_ACHIEVEMENTS,       0, DOWN, "JOIN_ACHV"     )  // applied silently
XRR_MSG( JOIN_ROUTES,             0, DOWN, "JOIN_ROUTE"    )  // opened_routes flag + discovered pairs
XRR_MSG( JOIN_DIFFICULTY,         0, DOWN, "JOIN_DIFF"     )
XRR_MSG( JOIN_ENCYCLOPEDIA,       0, DOWN, "JOIN_ENCY"     )  // applied silently
XRR_MSG( JOIN_SQUAD_REGISTRY,     0, DOWN, "JOIN_SQD_R"    )  // chunked; a re-join gets SQUAD_REGISTRY deltas

// jf=1: the peer's build, before the server exists, registers the host's rows.
XRR_MSG( WORLD_ROWS,              1, DOWN, "WORLD_ROWS"    )  // one world cut: BEGIN, packed row chunks, END
XRR_MSG( JOIN_PRE_COMPLETE,       1, DOWN, "JOIN_PRE_C"    )  // end of Phase A; held with the task bulk so it replays behind it
XRR_MSG( JOIN_BULK_COMPLETE,      0, DOWN, "JOIN_BULK_C"   )  // the peer's world-ready signal

// World / environment
XRR_MSG( TIME_SYNC,               0, DOWN, "TIME_SYNC"     )
XRR_MSG( TIME_ADVANCE_REQUEST,    0, UP,   "TIME_ADV_REQ"  )  // peer → host: an action's time cost; TIME_SYNC carries it back
XRR_MSG( SLEEP_REQUEST,           0, UP,   "SLEEP_REQ"     )  // proximity-gated; the host skips the clock
XRR_MSG( SLEEP_BEGIN,             0, DOWN, "SLEEP_BEGIN"   )  // fade-out FX only
XRR_MSG( WEATHER_SYNC,            0, DOWN, "WEATHER_SYNC"  )
XRR_MSG( EMISSION,                0, DOWN, "EMISSION"      )
XRR_MSG( EMISSION_SYNC_WITH,      0, DOWN, "EMISSION_SW"   )
XRR_MSG( ANOMALY_ZONES_SYNC,      0, DOWN, "ANOM_ZONES"    )  // host→world-subscribed peers after an emission and on each arrival: zone layers; per-zone state is ZONE_STATE
XRR_MSG( ZONE_STATE,              0, DOWN, "ZONE_STATE"    )  // the whole EZoneState per zone, via GE_ZONE_STATE_CHANGE
XRR_MSG( PULSE_ANOMALY,           0, ANY,  "PULSE_ANOM"    )  // any↔any: a Pulse strike position, replayed locally by every machine
XRR_MSG( WORLD_EFFECTOR,          0, DOWN, "W_EFFECTR"     )  // cosmetic: a scripted camera/pp/sound effector
XRR_MSG( LEVEL_MUSIC,             0, DOWN, "LEVEL_MUSIC"   )  // host → peer: the level music track and how far in it is

// jf=0: the first-update gate lands the apply on the m_data the level load rebuilt.
XRR_MSG( WORLD_MDATA,             0, DOWN, "WORLD_MDATA"   )  // one manifest key of the world m_data a peer never saves

// Tasks & quests
XRR_MSG( TASK_UPDATE,             0, DOWN, "TASK_UPDATE"   )
XRR_MSG( FORCED_TASK,             0, ANY,  "FORCED_TASK"   )
XRR_MSG( QUEST_LIST_REQUEST,      0, UP,   "Q_LIST_REQ"    )  // tasks of a locked NPC
XRR_MSG( QUEST_LIST_RESPONSE,     0, DOWN, "Q_LIST_RSP"    )  // available + ongoing task ids + pstor blob
XRR_MSG( QUEST_ACCEPT,            0, UP,   "Q_ACCEPT"      )  // task id + chosen fetch section/count
XRR_MSG( QUEST_SKIP,              0, UP,   "Q_SKIP"        )
XRR_MSG( QUEST_REWARD,            0, DOWN, "Q_REWARD"      )
XRR_MSG( TASK_ENEMY_SPOT,         0, DOWN, "TASK_ENEMY_SP" )  // the assault "Unknown enemy" spot, 5 s keepalive

// Player sync
XRR_MSG( PLAYER_STATE,            0, ANY,  "PLAYER_ST"     )  // position/state delta stream
XRR_MSG( PLAYER_EQUIPPED,         0, ANY,  "PLAYER_EQ"     )  // armor/weapon change
XRR_MSG( WPN_STATE_EDGE,          0, ANY,  "WPN_EDGE"      )  // any↔any: one SwitchState edge of the local player's held item
XRR_MSG( ACTOR_SHOTS,             0, ANY,  "ACTOR_SHOTS"   )  // any↔any: exact shell count for the local actor, per tick, + its fire ray
XRR_MSG( PLAYER_DIED,             0, ANY,  "PLAYER_DIE"    )  // the receiver calls Die() on the proxy
XRR_MSG( WOUNDED_STATE,           0, ANY,  "WOUNDED"       )  // ENTER/EXIT edges + directed RESCUE_REQUEST/RESULT
XRR_MSG( PEER_ACTOR_HIT,          0, ANY,  "PEER_ACT_H"    )  // peer → host (→ victim peer): PvP/FF
XRR_MSG( PLAYER_GRENADE_THROW,    0, ANY,  "PLAYER_GR"     )  // host mints, relays to all peers
XRR_MSG( PLAYER_INVENTORY,        0, UP,   "PL_INV"        )  // peer → host: full snapshot, recovery + on-demand
XRR_MSG( REQUEST_INVENTORY,       0, DOWN, "REQ_INV"       )
XRR_MSG( PLAYER_QUICKSLOTS,       0, UP,   "PL_QSLOTS"     )  // consumable quickslot assignments, on change

// Reports state the peer's own inventory (ADD, REMOVE, MUTATE); verbs ask the
// host to act (DROP, TAKE, BUY, GIVE, ...).
XRR_MSG( ITEM_INTENT,             0, ANY,  "ITEM_INTENT"   )  // peer → host (GIVE also host → recipient), per item: u8 op, then that op's own body
XRR_MSG( MONEY_TRANSFER,          0, ANY,  "MONEY_XFER"    )  // the sender deducts before sending; host relays or refunds
XRR_MSG( PEER_ANIM,               0, ANY,  "PEER_ANIM"     )  // item-use / instruments
XRR_MSG( PEER_PUSH,               0, ANY,  "PEER_PUSH"     )  // push an AFK avatar; walls block
XRR_MSG( PEER_TELEPORT_REQUEST,   0, UP,   "TP_REQ"        )  // peer reached a teleport effect
XRR_MSG( TELEPORT_ALL,            0, DOWN, "TP_ALL"        )  // radius-gated, so teammates follow
XRR_MSG( PLAYER_TAG,              0, ANY,  "PLAYER_TAG"    )  // PLACE/REMOVE a ping marker on an entity or a spot
XRR_MSG( PLAYER_CHAT,             0, ANY,  "PLAYER_CHAT"   )  // global: survives level transitions
XRR_MSG( PEER_PROGRESS,           0, ANY,  "PEER_PROG"     )  // rank, reputation, money: the peer owns the live value, the host persists it
XRR_MSG( PEER_PROGRESS_DELTA,     0, DOWN, "PROG_DELTA"    )  // rank/rep the engine cascade granted the peer's proxy
XRR_MSG( PEER_STATS,              0, ANY,  "PEER_STAT"     )  // game_statistics: peer-authored, host-persisted, SET on restore
XRR_MSG( PEER_CONDITION,          0, ANY,  "PEER_COND"     )  // condition blob (satiety, thirst, sleep, boosters, radiation, wounds): peer-authored, host-persisted
XRR_MSG( PEER_VAR,                0, ANY,  "PEER_VAR"      )  // key→value store, host-persisted and echoed back at respawn

// jf=1: RESTORE and SNAPSHOT_END ride behind LOAD_LEVEL, which reaches the peer
// at the menu; they drain into the actor-state hold.
XRR_MSG( PEER_PSTOR,              1, ANY,  "PEER_PSTOR"    )  // the peer's own pstor plus its m_data surrogate; sub-action first
XRR_MSG( PEER_DISGUISE,           0, UP,   "PEER_DISG"     )  // the peer decides its proxy's community
XRR_MSG( PEER_DISGUISE_INPUT,     0, UP,   "DISG_INPUT"    )  // the actor's half of the suspicion formula, 1 Hz while disguised
XRR_MSG( DISGUISE_EXPOSE,         0, DOWN, "DISG_EXPOSE"   )  // an NPC saw through it; the peer runs the local expose half
XRR_MSG( DISGUISE_SUSPICION,      0, DOWN, "DISG_SUSP"     )  // highest suspicion, so the vanilla bar reads true
XRR_MSG( DISGUISE_MIRROR,         0, DOWN, "DISG_MIRROR"   )  // cosmetic: one player's community on every other copy
XRR_MSG( PEER_FACTION_CHANGE,     0, UP,   "PEER_FACTION"  )  // TRUE faction; the host persists and applies it
XRR_MSG( HOST_FACTION_SET,        0, DOWN, "HOST_FACTION"  )  // host-delegated faction task
XRR_MSG( DISGUISE_RESTORE,        0, DOWN, "DISG_RESTORE"  )  // at respawn: seed the disguise and arm the reporter

// NPC / alife sync
XRR_MSG( ALIFE_ENTITY_ONLINE,     0, DOWN, "AL_ENT_ONL"    )
XRR_MSG( ENTITY_OFFLINE,          0, DOWN, "ENT_OFFLINE"   )  // ungated: the mirror goes offline and pins there
XRR_MSG( ENTITY_RELEASED,         0, DOWN, "ENT_RELEASE"   )  // truly released: not death, not offline
XRR_MSG( ALIFE_NPC_STATE_BULK,    0, DOWN, "AI_STATE_B"    )  // per-tick delta state
XRR_MSG( ALIFE_NPC_SCRIPT_ANIM,   0, DOWN, "AI_ANIM"       )  // flags 0xFF is the clear-all sentinel
XRR_MSG( ALIFE_NPC_WEAPON_CHANGE, 0, DOWN, "AI_WEAP_CH"    )
XRR_MSG( GRENADE_THROW,           0, DOWN, "GRENADE"       )  // NPC throws
XRR_MSG( NPC_DIED,                0, DOWN, "NPC_DIED"      )  // + killer id, resting spot
XRR_MSG( PEER_NPC_KILLED,         0, UP,   "PEER_NPC_K"    )
XRR_MSG( PEER_NPC_HIT,            0, UP,   "PEER_NPC_H"    )
XRR_MSG( PEER_NPC_HIT_ECHO,       0, DOWN, "PEER_NPC_E"    )  // the hit as applied + health after; raises the mirror's eHit
XRR_MSG( PEER_NPC_USE,            0, UP,   "PEER_NPC_U"    )  // a live monster's use-object callback, with the peer's proxy as who_use
XRR_MSG( NPC_HIT_PEER,            0, DOWN, "NPC_HIT_P"     )
XRR_MSG( NPC_SHOTS,               0, DOWN, "NPC_SHOTS"     )  // exact shell counts per firing NPC, per tick
XRR_MSG( MONSTER_CONTROL_EDGE,    0, DOWN, "MON_EDGE"      )  // every control-state edge on a mutant mirror
XRR_MSG( STALKER_PLANNER_EDGE,    0, DOWN, "ST_PLAN"       )  // drives the mirror's torso override
XRR_MSG( NPC_EDGE_BATCH,          0, DOWN, "NPC_EDGE_B"    )  // per-tick wrapper for the three reliable per-NPC edge messages
XRR_MSG( MONSTER_ABILITY_EFFECT,  0, DOWN, "MONST_ABIL"    )  // a special attack's effect on the peer's actor
XRR_MSG( SOUND,                   0, DOWN, "SOUND"         )
XRR_MSG( CORPSE_POSE,             0, DOWN, "CORPSE_POSE"   )  // ragdoll pose while awake, then one SETTLED frame
XRR_MSG( CORPSE_DRAG,             0, UP,   "CORPSE_DRAG"   )  // grab/release; the peer's proxy does the dragging

// NPC interaction (lock / trade / relations)
XRR_MSG( NPC_LOCK,                0, ANY,  "NPC_LOCK"      )  // exclusive claim on one NPC; purpose (TALK/TRADE) splits the gate
XRR_MSG( NPC_LOCK_RESULT,         0, DOWN, "NPC_LOCK_R"    )  // grant carries the NPC pstor snapshot
XRR_MSG( NPC_UNLOCK,              0, ANY,  "NPC_UNLCK"     )
XRR_MSG( NPC_FLAGS,               0, DOWN, "NPC_FLAGS"     )  // talkable + trader bits a mirror cannot derive
XRR_MSG( NPC_INFO_PORTION,        0, DOWN, "NPC_INFOP"     )  // host → peers: an NPC's npcx_ give/disable (companion flag + orders); join snapshot too
XRR_MSG( RELATION_SYNC,           0, DOWN, "REL_SYNC"      )  // the avatar's community goodwill vector + NPCs' personal goodwill toward it
XRR_MSG( PEER_GOODWILL,           0, UP,   "PEER_GW"       )  // a goodwill write toward the peer's actor (delta/set, shared/own)
XRR_MSG( COMMUNITY_RELATIONS,     0, DOWN, "COMM_RELS"     )  // the c2c matrix, full snapshot or one delta
XRR_MSG( NPC_COMMUNITY_CHANGE,    0, DOWN, "NPC_COMM"      )

// Map / PDA / notifications
XRR_MSG( MAP_SPOT_DELTA,          0, ANY,  "MAP_SPOT_D"    )  // role/sterrain/stash spot add + remove
XRR_MSG( SQUAD_REGISTRY,          0, DOWN, "SQUAD_REG"     )  // UPSERT/MOVE/REMOVE deltas; peers draw their own spots
XRR_MSG( MAP_MARK,                0, ANY,  "MAP_MARK"      )  // player map marks, sub-action first: peer→host requests, host→all results, SNAPSHOT to a joiner, FOCUS
XRR_MSG( GAME_NEWS,               0, DOWN, "GAME_NEWS"     )  // rebuilt in the peer's locale
XRR_MSG( PEER_SCREEN_MSG,         0, DOWN, "SCREEN_MSG"    )  // kind + arg; the peer composes the text
XRR_MSG( SCRIPT_EVENT,            0, ANY,  "SCRIPT_EVT"    )  // any↔any: a named mod event; the host stamps the sender
XRR_MSG( STAT_INCREMENT,          0, DOWN, "STAT_INC"      )
XRR_MSG( RANKING_REQUEST,         0, UP,   "RANK_REQ"      )
XRR_MSG( RANKING_RESPONSE,        0, DOWN, "RANK_RESP"     )  // opaque Lua blob
XRR_MSG( PDA_STASH_REVEAL,        0, UP,   "PDA_STASH_RV"  )  // from a looted NPC PDA
XRR_MSG( RF_BIND,                 0, DOWN, "RF_BIND"       )  // RF-receiver frequency tables; the host owns the roll
XRR_MSG( RADIO_CHANNEL_STATE,     0, DOWN, "RADIO_CH"      )  // one channel-clock transition, keyed by filename

// Containers / world items / world objects / interactables / shared ids
XRR_MSG( INTERACT,                0, ANY,  "INTERACT"      )  // door/campfire/button activate
XRR_MSG( LOGIC_SECTION,           0, ANY,  "LOGIC_SECTION" )  // an object's active xr_logic section (doors, restrictors)
XRR_MSG( RESTRICTOR_EFFECT,       0, DOWN, "RESTR_FX"      )  // host → peers: a restrictor condlist effect, run on the peer's copy; sub-action first
XRR_MSG( WORLD_OBJECT_SPAWN,      0, DOWN, "W_OBJ_SPW"     )  // a world object the rows don't carry (debris, unsaved); a split copy names its source + split bone
XRR_MSG( WORLD_OBJECT_REMOVE,     0, DOWN, "W_OBJ_REM"     )
XRR_MSG( WORLD_FIXTURE,           0, DOWN, "W_FIXTURE"     )  // creation rows (DELTA) or a fixture's se_object mutations (SE_MUTATE), by u16 sentinel

// jf=1: a transition's relocations precede LOAD_LEVEL on the wire; held behind it they
// would be dropped with the old world.
XRR_MSG( ALIFE_TELEPORT,          1, ANY,  "AL_TELEPORT"   )  // a world fixture's teleport_object: peer→host request, host→all apply; id, section, gvid, lvid, pos
XRR_MSG( PEER_STASH_DEPLOY,       0, UP,   "PEER_STASH"    )  // backpack/tent/sleepbag; the host mints + marks
XRR_MSG( DESPAWN_REQUEST,         0, UP,   "DESPAWN_REQ"   )  // u16 id, section: the host refuses an id whose section differs
XRR_MSG( WORLD_USE_INTENT,        0, UP,   "WORLD_USE"     )  // never relayed: the world half of a named use-verb
XRR_MSG( MUTANT_LOOT,             0, ANY,  "MUT_LOOT"      )  // REQUEST/STATE/CLOSE/LOOTED: the host locks and stores; the first looter rolls
XRR_MSG( ITEM_SPAWN,              0, DOWN, "ITEM_SPAWN"    )  // what creation rows don't carry: player items, a drop to the ground, unsaved items
XRR_MSG( ITEM_MOVE,               0, DOWN, "ITEM_MOVE"     )  // parent change
XRR_MSG( ITEM_REMOVE,             0, DOWN, "ITEM_REM"      )  // carries the cause
XRR_MSG( ITEM_STATE,              0, DOWN, "ITEM_STATE"    )  // field mutation on one item
XRR_MSG( CONTAINER_READY,         0, DOWN, "CONT_READY"    )  // the answer to CONTAINER_OPEN: flags, money, trade cfg; never items
XRR_MSG( CONTAINER_OPEN,          0, UP,   "CONT_OPEN"     )  // kind picks the host-side prep
XRR_MSG( ID_LEASE_GRANT,          0, DOWN, "ID_LEASE_G"    )  // refills and the CLIENT_READY fallback; the first lease rides WORLD_CREATE
XRR_MSG( ID_LEASE_REFILL,         0, UP,   "ID_LEASE_R"    )  // u64 claimed netid, u16 wanted
XRR_MSG( STATIC_RELEASED,         0, DOWN, "STATIC_REL"    )  // section-fingerprinted

// Physics / destroyable / artifact / telekinesis
XRR_MSG( PHYS_STATE_BULK,         0, DOWN, "PHYS_BULK"     )  // unreliable, 10 Hz
XRR_MSG( PHYS_IMPULSE,            0, ANY,  "PHYS_IMP"      )
XRR_MSG( PEER_DESTROYABLE_HIT,    0, UP,   "DESTR_HIT"     )  // destroyable/explosive/breakable object
XRR_MSG( DESTROYABLE_DESTROY,     0, DOWN, "DESTR_DEST"    )  // CDestroyablePhysicsObject or CBreakableObject
XRR_MSG( EXPLOSIVE_EXPLODE,       0, DOWN, "EXPL_EXPL"     )
XRR_MSG( PEER_MINE_PLANT,         0, UP,   "MINE_PLANT"    )  // trigger + blast stay host-authoritative
XRR_MSG( ARTIFACT_POS,            0, DOWN, "ART_POS"       )  // unreliable, 5 Hz
XRR_MSG( ARTIFACT_REVEAL,         0, ANY,  "ART_REVEAL"    )
XRR_MSG( DETECTOR_BEEP,           0, ANY,  "DET_BEEP"      )  // unreliable
XRR_MSG( TELE_GRAB,               0, DOWN, "TELE_GRAB"     )
XRR_MSG( TELE_RELEASE,            0, DOWN, "TELE_RLSE"     )  // released or fired

// AI helicopter: a row on the peer, which mirrors the host's.
XRR_MSG( HELI_STATE,              0, DOWN, "HELI_ST"       )  // unreliable ~18 Hz: pose + combat and dead flags; the peer interpolates and fires
XRR_MSG( HELI_LIFECYCLE,          0, DOWN, "HELI_LIFE"     )  // EXPLODE edge; the peer replays it, suppressing its own
XRR_MSG( PEER_HELI_HIT,           0, UP,   "HELI_HIT"      )

// Mounted guns
XRR_MSG( MOUNTED_GUN_STATE,       0, ANY,  "MGUN_ST"       )  // unreliable 10 Hz: active car weapons' firing flag + desired direction; host→all, or a manning peer→host→relay

// Vehicles
XRR_MSG( VEHICLE_SEAT,            0, ANY,  "VEH_SEAT"      )  // car id + occupant netid (0 = vacant, ~0 = refused, host→claimant) + seat (0 = driver); per seat: peer→host claim/exit, host→all edges
XRR_MSG( VEHICLE_STATE,           0, ANY,  "VEH_ST"        )  // unreliable ≤30 Hz, reliable on an engine/lights edge: one car's pose + flags + rpm + gear; driver→host→relay or host→all
XRR_MSG( VEHICLE_DAMAGE,          0, DOWN, "VEH_DMG"       )  // host→world-subscribed peers on a damage level edge, host→joiner per car: car, wheel and door healths

// Cross-cutting deltas
// jf=1: drains into the actor-state hold in wire order with the gives it interleaves with.
XRR_MSG( INFO_PORTION_DISABLE,    1, ANY,  "INFOP_DIS"     )  // any↔any; re-broadcast to the others
XRR_MSG( ACHIEVEMENT_EARNED,      0, ANY,  "ACHV_EARN"     )  // every machine runs its own reward path
XRR_MSG( ROUTE_OPENED,            0, ANY,  "ROUTE_OPEN"    )
XRR_MSG( ENCYCLOPEDIA_UNLOCKED,   0, ANY,  "ENCY_UNLCK"    )  // notes notify on arrival, articles apply silently
