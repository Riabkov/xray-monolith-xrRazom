// The slot table: one row per XrrMsgType value, and the only place a value, a
// join-flow verdict or an RPC-stats log name is written. Expanded over one TU
// chain — the enum in xrr_net_rpc.h, then the log-name switch, the join-flow
// lookup and the self-check arrays in xrr_net_rpc.cpp — so those cannot drift.
// VALUE is permanent: take the next free number, never re-mint a retired one.
// JOINFLOW 1 = dispatch_pending_join drains it ahead of the first-update gate;
// the rows whose verdict is not obvious say why. SHORT is the RPC-stats name.
// Not includable alone: every site #defines both macros and #undefs them after,
// and there is NO include guard — the k_msg_row_count assert is the tripwire.

// --- Session & lifecycle ---
XRR_MSG( HELLO,                   0x00, 0, "HELLO"         )  // handshake: protocol version, identity, config fingerprint
XRR_MSG( HELLO_MODS_DIFF,         0xAB, 0, "MODS_DIFF"     )  // host → rejected peer: config manifest, so a log names the mismatch
XRR_MSG( PEER_CHARACTER_SELECT,   0x83, 0, "PEER_CHAR_SELECT" )  // peer → host: chosen faction, money, loadout; host replies LOAD_LEVEL
XRR_MSG( SHOW_START,              0x01, 1, "SHOW_START"    )  // initial join only: set target level + show faction UI
XRR_MSG( LOAD_LEVEL,              0x02, 1, "LOAD_LEVEL"    )  // level transition (no UI): reconnect or in-game zone change
XRR_MSG( CLIENT_READY,            0x03, 0, "CLIENT_READY"  )  // peer → host: world built, ready for the join bulk
XRR_MSG( PEER_LEVEL_REQUEST,      0x04, 0, "PEER_LVL_R"    )  // peer → host: peer entered a level changer, request group transition
XRR_MSG( TRANSITION_PENDING,      0x9C, 0, "TRANS_PEND"    )  // any↔any: a transition was accepted; everyone else fades + locks input
XRR_MSG( SESSION_RESET,           0x05, 1, "SESS_RESET"    )  // host → peers: session ending, clean up and disconnect
XRR_MSG( PEER_QUICKSAVE_REQUEST,  0x06, 0, "PEER_QSAVE"    )  // peer → host: request quicksave (u64 snetid of the requester)
XRR_MSG( PEER_LOAD_LAST_SAVE_REQUEST, 0x07, 0, "PEER_LOAD"     )  // peer → host: request load of most recent save
XRR_MSG( HOST_GAME_SAVED,         0x08, 0, "GAME_SAVED"    )  // host → all peers: game saved notification
XRR_MSG( PLAYER_NAME_CHANGE,      0x9D, 0, "NAME_CHG"      )  // REQUEST/NOTIFY/REJECT — the nick is the PeerDb key, so host-validated

// Sent at HELLO accept, so it must reach the peer's C++ before SHOW_START
// builds the world whose mods read those values at module load. jf=1 because
// only dispatch_pending_join runs while the peer is still at the menu.
XRR_MSG( MCM_AUTHORITY,           0xB4, 1, "MCM_AUTH"      )  // host → peer: an overlay of the host's authored MCM values, never a write

// --- Join-time bulk & gates ---
// Numeric order is cosmetic — the join-sync send sequence sets wire order.
XRR_MSG( ALIFE_ONLINE_BULK,       0x09, 0, "AL_ONL_BULK"   )  // snapshot of online stalkers/monsters on host level
XRR_MSG_RETIRED( 0x0A )                                       // was JOIN_ENTITIES_BULK — a loot-flag census the peer never read
XRR_MSG( JOIN_ACTOR_PSTOR,        0x0B, 1, "JOIN_PSTOR"    )  // actor pstor, host-owned essentials allowlist (xrr_pstor_essentials.h)
XRR_MSG( JOIN_TASK_BULK,          0x0C, 1, "JOIN_TASK_B"   )
XRR_MSG( JOIN_MAP_SPOTS,          0x0D, 0, "JOIN_MAP_SP"   )
XRR_MSG_RETIRED( 0x0E )                                       // was JOIN_FACTION_SPOTS — the pipeline it fed is SQUAD_REGISTRY now
XRR_MSG( JOIN_STASH_SPOTS,        0x0F, 0, "JOIN_STASH"    )  // bulk treasure spots; hints ride as parts, rebuilt in the peer's locale
XRR_MSG( JOIN_INFO_PORTIONS,      0x10, 1, "JOIN_INFOP"    )  // bulk give of every set info portion (INFO_PORTION_DISABLE is the pair)
XRR_MSG( JOIN_INTERACTABLES,      0x11, 0, "JOIN_INTER"    )  // bulk campfire/door state
XRR_MSG( JOIN_WORLD_ITEMS,        0x12, 0, "JOIN_W_ITM"    )  // every free-standing ground item; links or spawns, never releases
XRR_MSG_RETIRED( 0x13 )                                       // was the world-object auth bulk — JOIN_WORLD_SEED owns that ground now
XRR_MSG( JOIN_DESTROYED_OBJECTS,  0x14, 0, "JOIN_DESTR"    )  // bulk of already-destroyed object IDs
XRR_MSG( JOIN_PHYS_OBJECTS,       0x15, 0, "JOIN_PHYS"     )  // displaced physics objects bulk (reliable)
XRR_MSG( JOIN_ARTIFACT_PATHS,     0x16, 0, "JOIN_ART_P"    )  // path/force data for wild artifacts
XRR_MSG( JOIN_TORRID_ZONES,       0x17, 0, "JOIN_TORRD"    )  // torrid zone animator time sync
XRR_MSG( JOIN_EXPLOSIVES_AUTH,    0x18, 0, "JOIN_EXPL_A"   )  // every explosive prop id the host holds; the peer releases the rest
XRR_MSG( JOIN_ACHIEVEMENTS,       0x19, 0, "JOIN_ACHV"     )  // bulk unlock list, applied silently (ACHIEVEMENT_EARNED is the pair)
XRR_MSG( JOIN_ROUTES,             0x1A, 0, "JOIN_ROUTE"    )  // opened_routes flag + discovered pairs (ROUTE_OPENED is the pair)
XRR_MSG( JOIN_DIFFICULTY,         0x1B, 0, "JOIN_DIFF"     )
XRR_MSG( JOIN_ENCYCLOPEDIA,       0x86, 0, "JOIN_ENCY"     )  // unlocked notes + articles, silent (ENCYCLOPEDIA_UNLOCKED is the pair)
XRR_MSG( JOIN_SQUAD_REGISTRY,     0x9A, 0, "JOIN_SQD_R"    )  // full squad snapshot, chunked; a re-join gets SQUAD_REGISTRY deltas

// Precedes LOAD_LEVEL on the wire and must precede it in dispatch — the
// world-create seam applies whatever is stashed by then. Off join flow,
// LOAD_LEVEL overtakes it and the world builds from an empty stash.
XRR_MSG( JOIN_WORLD_SEED,         0xB1, 1, "JOIN_WSEED"    )  // every parentless runtime world fixture a fresh world build cannot make
XRR_MSG( JOIN_PRE_COMPLETE,       0x1C, 1, "JOIN_PRE_C"    )  // empty: end of Phase A; opens the peer's first-update gate
XRR_MSG( JOIN_BULK_COMPLETE,      0x1D, 0, "JOIN_BULK_C"   )  // Phase B + mirror spawns delivered: the peer's world-ready signal

// --- World / environment ---
XRR_MSG( TIME_SYNC,               0x1E, 0, "TIME_SYNC"     )  // host → peers: the authoritative game clock
XRR_MSG( TIME_ADVANCE_REQUEST,    0xB9, 0, "TIME_ADV_REQ"  )  // peer → host: forward an action's time cost; TIME_SYNC carries it back
XRR_MSG( SLEEP_REQUEST,           0x79, 0, "SLEEP_REQ"     )  // peer → host: request a sleep (proximity-gated, host skips the clock)
XRR_MSG( SLEEP_BEGIN,             0x7A, 0, "SLEEP_BEGIN"   )  // host → peer(s): begin fade-out FX (informational)
XRR_MSG( WEATHER_SYNC,            0x1F, 0, "WEATHER_SYNC"  )
XRR_MSG( EMISSION,                0x20, 0, "EMISSION"      )
XRR_MSG( EMISSION_SYNC_WITH,      0x21, 0, "EMISSION_SW"   )
XRR_MSG( ANOMALY_ZONES_SYNC,      0x22, 0, "ANOM_ZONES"    )  // host → peer(s): anomaly zone layers (per-zone state is ZONE_STATE)
XRR_MSG( ZONE_STATE,              0xB3, 0, "ZONE_STATE"    )  // host → peers: the whole EZoneState per zone, via GE_ZONE_STATE_CHANGE
XRR_MSG( PULSE_ANOMALY,           0x7F, 0, "PULSE_ANOM"    )  // any↔any: a Pulse strike position, replayed locally by every machine
XRR_MSG( WORLD_HUD_TIMER,         0x94, 0, "HUD_TIMER"     )  // host → peers (cosmetic): mirror an sr_timer countdown onto the HUD
XRR_MSG( WORLD_EFFECTOR,          0x95, 0, "W_EFFECTR"     )  // host → peers (cosmetic): replay a scripted camera/pp/sound effector

// jf=0 deliberately: waiting for the first-update gate is what lands the apply
// on the FINAL m_data, the one the level load has already rebuilt.
XRR_MSG( WORLD_MDATA,             0xBA, 0, "WORLD_MDATA"   )  // host → peers: one manifest key of the world m_data a peer never saves

// --- Tasks & quests ---
XRR_MSG( TASK_UPDATE,             0x23, 0, "TASK_UPDATE"   )
XRR_MSG( TASK_SYNC_WITH,          0x24, 0, "TASK_SYNC_W"   )
XRR_MSG( FORCED_TASK,             0x25, 0, "FORCED_TASK"   )
XRR_MSG( QUEST_LIST_REQUEST,      0x26, 0, "Q_LIST_REQ"    )  // peer → host: request available tasks for a locked NPC
XRR_MSG( QUEST_LIST_RESPONSE,     0x27, 0, "Q_LIST_RSP"    )  // host → peer: available + ongoing task IDs + pstor blob
XRR_MSG( QUEST_ACCEPT,            0x28, 0, "Q_ACCEPT"      )  // peer → host: accept a task by ID (+ chosen fetch sec/count)
XRR_MSG( QUEST_SKIP,              0x29, 0, "Q_SKIP"        )  // peer → host: decline the current task offer
XRR_MSG( QUEST_REWARD,            0x2A, 0, "Q_REWARD"      )  // host → all peers: reward distribution on completion
XRR_MSG_RETIRED( 0x2B )                                       // was QUEST_FETCH_UPDATE — party fetch counts come from peer_db now
XRR_MSG( TASK_ENEMY_SPOT,         0x9E, 0, "TASK_ENEMY_SP" )  // host → peers: the assault "Unknown enemy" spot, 5 s keepalive

// --- Player sync ---
XRR_MSG( PLAYER_STATE,            0x2C, 0, "PLAYER_ST"     )  // player position/state delta stream
XRR_MSG( PLAYER_EQUIPPED,         0x2D, 0, "PLAYER_EQ"     )  // player armor/weapon change event
XRR_MSG( WPN_STATE_EDGE,          0x9B, 0, "WPN_EDGE"      )  // any↔any: one SwitchState edge for the local player's held item
XRR_MSG( ACTOR_SHOTS,             0x7E, 0, "ACTOR_SHOTS"   )  // any↔any: exact shell count for the local actor, per tick
XRR_MSG( PLAYER_DIED,             0x2E, 0, "PLAYER_DIE"    )  // local actor died — call Die() on the proxy
XRR_MSG( WOUNDED_STATE,           0xAA, 0, "WOUNDED"       )  // ENTER/EXIT edges + directed RESCUE_REQUEST/RESULT
XRR_MSG( PEER_ACTOR_HIT,          0x2F, 0, "PEER_ACT_H"    )  // peer → host (→ victim peer): peer hit a player avatar (PvP/FF)
XRR_MSG( PLAYER_GRENADE_THROW,    0x30, 0, "PLAYER_GR"     )  // player missile throw; host mints, relays to ALL peers
XRR_MSG_RETIRED( 0x31 )                                       // was PLAYER_GRENADE_LINK — the thrower adopts the host id instead
XRR_MSG_RETIRED( 0x32 )                                       // was PLAYER_ITEM_DROP — ITEM_INTENT op DROP
XRR_MSG_RETIRED( 0x33 )                                       // was PLAYER_ITEM_PICKUP — ITEM_INTENT op TAKE_GROUND
XRR_MSG( PLAYER_INVENTORY,        0x34, 0, "PL_INV"        )  // peer → host: full inventory snapshot (recovery + on-demand)
XRR_MSG( REQUEST_INVENTORY,       0x35, 0, "REQ_INV"       )  // host → peers: request an immediate PLAYER_INVENTORY
XRR_MSG( PLAYER_QUICKSLOTS,       0x36, 0, "PL_QSLOTS"     )  // peer → host: consumable quickslot assignments (on change)

// One envelope for every per-item intent. Reports state the peer's own
// inventory (ADD, REMOVE, MUTATE); verbs ask the host to act (TAKE_GROUND,
// DROP, TAKE, PUT, DETACH_ADDON, UNLOAD, BUY, SELL, GIVE, DISASSEMBLE). The op
// byte and each body are read in xrr_handle_inv_item_op.
XRR_MSG( ITEM_INTENT,             0x37, 0, "ITEM_INTENT"   )  // peer → host, per item: u8 op, then that op's own body
XRR_MSG( MONEY_TRANSFER,          0xAC, 0, "MONEY_XFER"    )  // sender-authoritative: deducts before sending; host relays or refunds
XRR_MSG( PEER_ANIM,               0x38, 0, "PEER_ANIM"     )  // peer animation state (item-use / instruments)
XRR_MSG( PEER_PUSH,               0x39, 0, "PEER_PUSH"     )  // peer → host → peer: push an AFK avatar (AddControlVel, walls block)
XRR_MSG_RETIRED( 0x3A )                                       // was PEER_GIVE_ITEM — ITEM_INTENT op GIVE
XRR_MSG( PEER_TELEPORT_REQUEST,   0x7B, 0, "TP_REQ"        )  // peer → host: reached a teleport effect
XRR_MSG( TELEPORT_ALL,            0x7C, 0, "TP_ALL"        )  // host → peers: authoritative radius-gated move, so teammates follow
XRR_MSG( PLAYER_TAG,              0x84, 0, "PLAYER_TAG"    )  // any↔any: PLACE/REMOVE a ping marker on an entity or a spot
XRR_MSG( PLAYER_CHAT,             0x88, 0, "PLAYER_CHAT"   )  // any↔any: one chat line, global — it survives level transitions
XRR_MSG( PEER_PROGRESS,           0x80, 0, "PEER_PROG"     )  // rank + reputation: the peer owns the live value, the host persists it
XRR_MSG( PEER_PROGRESS_DELTA,     0xB7, 0, "PROG_DELTA"    )  // host → peer: rank/rep the engine cascade granted its proxy
XRR_MSG( PEER_STATS,              0x81, 0, "PEER_STAT"     )  // game_statistics blob: peer-authored, host-persisted, SET on restore
XRR_MSG( PEER_CONDITION,          0x89, 0, "PEER_COND"     )  // hunger/thirst/sleep blob: peer-authored, host-persisted
XRR_MSG( PEER_VAR,                0xAF, 0, "PEER_VAR"      )  // peer key→value store, host-persisted and echoed back at respawn

// jf=1 because RESTORE lands in Phase A, before the first-update gate; off join
// flow it would queue past its own readers. Dispatching it at the menu is safe:
// the apply no-ops key by key until db.actor exists.
XRR_MSG( PEER_PSTOR,              0xB5, 1, "PEER_PSTOR"    )  // the peer's own pstor plus its m_data surrogate; sub-action first
XRR_MSG( PEER_DISGUISE,           0x8B, 0, "PEER_DISG"     )  // peer → host: apply this community to my proxy (the peer decides)
XRR_MSG( PEER_DISGUISE_INPUT,     0x8C, 0, "DISG_INPUT"    )  // peer → host: the actor's half of the suspicion formula, ~2 Hz
XRR_MSG( DISGUISE_EXPOSE,         0x8D, 0, "DISG_EXPOSE"   )  // host → peer: an NPC saw through it; run the local expose half
XRR_MSG( DISGUISE_SUSPICION,      0x8E, 0, "DISG_SUSP"     )  // host → peer: highest suspicion, so the vanilla bar reads true
XRR_MSG( DISGUISE_MIRROR,         0x8F, 0, "DISG_MIRROR"   )  // host → peers (cosmetic): one player's community on every other copy
XRR_MSG( PEER_FACTION_CHANGE,     0x90, 0, "PEER_FACTION"  )  // peer → host: TRUE faction changed; host persists it and applies it
XRR_MSG( HOST_FACTION_SET,        0x91, 0, "HOST_FACTION"  )  // host → peer: set your TRUE faction (host-delegated faction task)
XRR_MSG( DISGUISE_RESTORE,        0x92, 0, "DISG_RESTORE"  )  // host → peer at respawn: seed the disguise and arm the reporter

// --- NPC / alife sync ---
XRR_MSG( ALIFE_ENTITY_ONLINE,     0x3B, 0, "AL_ENT_ONL"    )  // entity went online on host level → create mirror on client
XRR_MSG( ENTITY_OFFLINE,          0x8A, 0, "ENT_OFFLINE"   )  // host → peers, ungated: the mirror goes offline and pins there
XRR_MSG( ENTITY_RELEASED,         0x3C, 0, "ENT_RELEASE"   )  // TRULY released → tear down the mirror. Not death, not offline
XRR_MSG( ALIFE_NPC_STATE_BULK,    0x3D, 0, "AI_STATE_B"    )  // per-tick delta state for online stalkers/monsters
XRR_MSG( ALIFE_NPC_SCRIPT_ANIM,   0x3E, 0, "AI_ANIM"       )  // NPC play_cycle / add_animation (flags 0xFF/0xFE/0xFD are sentinels)
XRR_MSG( ALIFE_NPC_WEAPON_CHANGE, 0x3F, 0, "AI_WEAP_CH"    )  // NPC active weapon section changed
XRR_MSG_RETIRED( 0x40 )                                       // was ALIFE_NPC_INVENTORY — CONTAINER_SNAPSHOT kind=NPC
XRR_MSG( GRENADE_THROW,           0x41, 0, "GRENADE"       )  // NPC grenade throw event
XRR_MSG( NPC_DIED,                0x42, 0, "NPC_DIED"      )  // NPC died — the peer ragdolls its mirror via Die()
XRR_MSG( PEER_NPC_KILLED,         0x43, 0, "PEER_NPC_K"    )  // peer → host: peer killed an NPC (host_id), host triggers death
XRR_MSG( PEER_NPC_HIT,            0x44, 0, "PEER_NPC_H"    )  // peer → host: the peer's actor hit a mirrored NPC
XRR_MSG( NPC_HIT_PEER,            0x45, 0, "NPC_HIT_P"     )  // host → peer: a mirrored NPC hit the peer's player proxy
XRR_MSG( NPC_SHOTS,               0x7D, 0, "NPC_SHOTS"     )  // host → peers: exact shell counts per firing NPC, per tick
XRR_MSG( MONSTER_CONTROL_EDGE,    0x46, 0, "MON_EDGE"      )  // every control-state edge on a mutant mirror; peer drives CControl*
XRR_MSG( STALKER_PLANNER_EDGE,    0x47, 0, "ST_PLAN"       )  // planner state_id edge; drives the mirror's torso override
XRR_MSG( NPC_EDGE_BATCH,          0xB6, 0, "NPC_EDGE_B"    )  // per-tick wrapper for the three reliable per-NPC edge messages
XRR_MSG( MONSTER_ABILITY_EFFECT,  0x48, 0, "MONST_ABIL"    )  // host → peer: monster special attack effect on the peer's actor
XRR_MSG( SOUND,                   0x49, 0, "SOUND"         )  // NPC sound replication
XRR_MSG( CORPSE_POSE,             0x97, 0, "CORPSE_POSE"   )  // host → peers: ragdoll pose while awake, then one SETTLED frame
XRR_MSG( CORPSE_DRAG,             0x98, 0, "CORPSE_DRAG"   )  // peer → host: grab/release; the peer's proxy does the dragging

// --- NPC interaction (lock / trade / relations) ---
XRR_MSG( NPC_LOCK,                0x4A, 0, "NPC_LOCK"      )  // exclusive claim on one NPC; purpose (TALK/TRADE) splits the gate
XRR_MSG( NPC_LOCK_RESULT,         0x4B, 0, "NPC_LOCK_R"    )  // host → peer: grant/deny (+ NPC pstor snapshot on grant)
XRR_MSG( NPC_UNLOCK,              0x4C, 0, "NPC_UNLCK"     )  // peer → host → all: release the NPC dialog lock
XRR_MSG( NPC_FLAGS,               0xB0, 0, "NPC_FLAGS"     )  // host → peers: talkable + trader bits a mirror cannot derive
XRR_MSG_RETIRED( 0x4D )                                       // was TRADER_STOCK — CONTAINER_OPEN kind=NPC
XRR_MSG_RETIRED( 0x4E )                                       // was TRADER_STOCK_RESP — CONTAINER_SNAPSHOT kind=NPC
XRR_MSG_RETIRED( 0x4F )                                       // was TRADER_BUY — ITEM_INTENT op BUY
XRR_MSG_RETIRED( 0x50 )                                       // was TRADER_SELL — ITEM_INTENT op SELL
XRR_MSG_RETIRED( 0x51 )                                       // was TRADER_DELTA — trade transfers ride ITEM_MOVE
XRR_MSG( RELATION_SYNC,           0x52, 0, "REL_SYNC"      )  // host → peer: community goodwill + rep/rank after the cascade
XRR_MSG( COMMUNITY_RELATIONS,     0xAD, 0, "COMM_RELS"     )  // host → peer: the c2c matrix, full snapshot or one delta
XRR_MSG( NPC_COMMUNITY_CHANGE,    0xAE, 0, "NPC_COMM"      )  // host → peers: a live NPC's community changed; mirror + CSE

// --- Map / PDA / notifications ---
XRR_MSG( MAP_SPOT_DELTA,          0x53, 0, "MAP_SPOT_D"    )  // host → peers: role/sterrain/stash spot add + remove
XRR_MSG( SQUAD_REGISTRY,          0x99, 0, "SQUAD_REG"     )  // host → peers: UPSERT/MOVE/REMOVE deltas; peers draw their own spots
XRR_MSG( GAME_NEWS,               0x54, 0, "GAME_NEWS"     )  // host → peers: PDA notification, rebuilt in the peer's locale
XRR_MSG( PEER_SCREEN_MSG,         0x82, 0, "SCREEN_MSG"    )  // host → one peer: kind + arg; the peer composes the text
XRR_MSG( STAT_INCREMENT,          0x55, 0, "STAT_INC"      )  // host → peer(s): increment a game_statistics counter
XRR_MSG( RANKING_REQUEST,         0x56, 0, "RANK_REQ"      )  // peer → host: request the ranking list (carries actor rank)
XRR_MSG( RANKING_RESPONSE,        0x57, 0, "RANK_RESP"     )  // host → peer: top-N ranking entries (opaque Lua blob)
XRR_MSG( PDA_INFO,                0x58, 0, "PDA_INFO"      )  // host → all: NPC PDA generated info blob
XRR_MSG( PDA_STASH_REVEAL,        0x59, 0, "PDA_STASH_RV"  )  // peer → host: stash reveal from a looted NPC PDA
XRR_MSG( RF_BIND,                 0x93, 0, "RF_BIND"       )  // host → peers: RF-receiver frequency tables (the host owns the roll)
XRR_MSG( RADIO_CHANNEL_STATE,     0xB8, 0, "RADIO_CH"      )  // host → peers: one channel-clock transition, keyed by filename

// --- Containers / world items / world objects / interactables / shared ids ---
XRR_MSG( INTERACT,                0x5A, 0, "INTERACT"      )  // door/campfire/button activate (paired with JOIN_INTERACTABLES)
XRR_MSG( DOOR_STATE,              0x87, 0, "DOOR_STATE"    )  // any↔any: the door's active xr_logic section, not a bool
XRR_MSG_RETIRED( 0x5B )                                       // was CONTAINER_REQUEST — CONTAINER_OPEN kind box/corpse
XRR_MSG_RETIRED( 0x5C )                                       // was CONTAINER_CONTENTS — CONTAINER_SNAPSHOT kind box/corpse
XRR_MSG_RETIRED( 0x5D )                                       // was CONTAINER_DELTA — ITEM_INTENT TAKE/PUT/DETACH_ADDON/UNLOAD
XRR_MSG_RETIRED( 0x5E )                                       // was WORLD_ITEM_SPAWN — ITEM_SPAWN / ITEM_MOVE
XRR_MSG_RETIRED( 0x5F )                                       // was WORLD_ITEM_REMOVE — a pickup is a MOVE, not a removal
XRR_MSG_RETIRED( 0x60 )                                       // was WORLD_ITEM_LINK_LOCAL — a drop keeps its id, so nothing to map
XRR_MSG( WORLD_OBJECT_SPAWN,      0x61, 0, "W_OBJ_SPW"     )  // host → peers: non-item dynamic visual came online (debris, lamps)
XRR_MSG( WORLD_OBJECT_REMOVE,     0x62, 0, "W_OBJ_REM"     )  // host → peers: non-item dynamic visual destroyed or offline
XRR_MSG( PEER_STASH_DEPLOY,       0x63, 0, "PEER_STASH"    )  // peer → host: deploy backpack/tent/sleepbag; the host mints + marks
XRR_MSG( DESPAWN_REQUEST,         0x64, 0, "DESPAWN_REQ"   )
XRR_MSG( WORLD_USE_INTENT,        0xB2, 0, "WORLD_USE"     )  // peer → host, never relayed: run the world half of a named use-verb
XRR_MSG_RETIRED( 0x96 )                                       // was PARTY_ITEM_CONSUME — the host destroys by id, ITEM_REMOVE follows
XRR_MSG( MUTANT_LOOT,             0x9F, 0, "MUT_LOOT"      )  // REQUEST/STATE/CLOSE/LOOTED: the host rolls mutant parts exactly once
XRR_MSG( ITEM_SPAWN,              0xA4, 0, "ITEM_SPAWN"    )  // an item appeared free-standing; the peer links or spawns
XRR_MSG( ITEM_MOVE,               0xA5, 0, "ITEM_MOVE"     )  // an existing item changed parent — the ownership seam states it
XRR_MSG( ITEM_REMOVE,             0xA6, 0, "ITEM_REM"      )  // left the world, WITH the cause; OFFLINE must never free the id
XRR_MSG( ITEM_STATE,              0xA7, 0, "ITEM_STATE"    )  // host → peers: field mutation on one item, mirroring ITEM_INTENT
XRR_MSG( CONTAINER_SNAPSHOT,      0xA8, 0, "CONT_SNAP"     )  // host → peer, chunked: ONE owner's full contents; FINAL reconciles
XRR_MSG( CONTAINER_OPEN,          0xA9, 0, "CONT_OPEN"     )  // peer → host: send me this container; kind picks the host-side prep
XRR_MSG( ID_LEASE_GRANT,          0xA0, 0, "ID_LEASE_G"    )  // host → peer: leased ids — refills only, the first rides LOAD_LEVEL
XRR_MSG( ID_LEASE_REFILL,         0xA1, 0, "ID_LEASE_R"    )  // peer → host: u16 wanted — the pool ran low, mint another batch
XRR_MSG( STATIC_RELEASED,         0xA2, 0, "STATIC_REL"    )  // host → peers: statics released this session, section-fingerprinted

// jf=1 because it must run before any join sweep adopts an id, or those adopts
// probe ids still held by the ghosts this frees. The extra wait for the world
// lives in is_join_flow_msg.
XRR_MSG( STATIC_LIVE_SET,         0xA3, 1, "STATIC_SET"    )  // bitset of the host's live spawn ids; the peer frees the ghosts

// --- Physics / destroyable / artifact / telekinesis ---
XRR_MSG( PHYS_STATE_BULK,         0x65, 0, "PHYS_BULK"     )  // host → peer: batched physics correction (unreliable, 10 Hz)
XRR_MSG( PHYS_IMPULSE,            0x66, 0, "PHYS_IMP"      )  // bidirectional: physics impulse event (reliable)
XRR_MSG( PEER_DESTROYABLE_HIT,    0x67, 0, "DESTR_HIT"     )  // peer → host: peer hit a destroyable/explosive/breakable object
XRR_MSG( DESTROYABLE_DESTROY,     0x68, 0, "DESTR_DEST"    )  // host → all: CDestroyablePhysicsObject or CBreakableObject destroyed
XRR_MSG( EXPLOSIVE_EXPLODE,       0x69, 0, "EXPL_EXPL"     )  // host → all: CExplosiveItem exploded
XRR_MSG( PEER_MINE_PLANT,         0x77, 0, "MINE_PLANT"    )  // peer → host: plant a mine; trigger + blast stay host-authoritative
XRR_MSG_RETIRED( 0x78 )                                       // was MINE_SYNC — peers no longer run trigger loops
XRR_MSG( ARTIFACT_POS,            0x6A, 0, "ART_POS"       )  // host → peer: wild artifact position correction (unreliable, 5 Hz)
XRR_MSG( ARTIFACT_REVEAL,         0x6B, 0, "ART_REVEAL"    )  // bidirectional: detector revealed an artifact
XRR_MSG( DETECTOR_BEEP,           0x6C, 0, "DET_BEEP"      )  // bidirectional: detector beeped (unreliable)
XRR_MSG( TELE_GRAB,               0x6D, 0, "TELE_GRAB"     )  // host → all: physics object grabbed by telekinesis (reliable)
XRR_MSG( TELE_RELEASE,            0x6E, 0, "TELE_RLSE"     )  // host → all: object released or fired (reliable)

// --- AI helicopter sync (host-authoritative kinematic mirror) ---
// A heli is a kinematic CEntity riding a shared all.spawn id, so these key on
// that id directly. Only HELI_SPAWN mints.
XRR_MSG( HELI_STATE,              0x6F, 0, "HELI_ST"       )  // unreliable ~18 Hz: pose + combat flags; the peer interpolates and fires
XRR_MSG( HELI_LIFECYCLE,          0x70, 0, "HELI_LIFE"     )  // reliable: DEATH / EXPLODE edge; the peer replays, suppressing its own
XRR_MSG( PEER_HELI_HIT,           0x71, 0, "HELI_HIT"      )  // peer → host: peer damaged the heli (mirrors PEER_DESTROYABLE_HIT)
XRR_MSG( HELI_SPAWN,              0x72, 0, "HELI_SPWN"     )  // mint a mirror for a host-only heli absent from the peer's all.spawn
XRR_MSG( HELI_REMOVE,             0x73, 0, "HELI_RMV"      )  // host → peer: release the mirror helicopter

// --- Cross-cutting deltas (mid-game; bulk counterparts live in the join section) ---
XRR_MSG( INFO_PORTION_DISABLE,    0x74, 0, "INFOP_DIS"     )  // any↔any: an info portion was disabled; re-broadcast to the others
XRR_MSG( ACHIEVEMENT_EARNED,      0x75, 0, "ACHV_EARN"     )  // any↔any: one unlock; every machine runs its own reward path
XRR_MSG( ROUTE_OPENED,            0x76, 0, "ROUTE_OPEN"    )  // any↔any: a route opened; recipients apply via txr_routes
XRR_MSG( ENCYCLOPEDIA_UNLOCKED,   0x85, 0, "ENCY_UNLCK"    )  // any↔any: notes notify on arrival, articles apply silently
