# Peer Reputation / Rank / Goodwill Persistence — xrRazom

## Problem

A connecting peer's PDA showed **reputation, rank and faction goodwill zeroed or
frozen** after join / level transition. Three distinct bugs, found in sequence:

1. The host's proxy was the only persistence authority but only ever received
   *combat* relation changes; `RELATION_SYNC` then absolute-SET the peer's
   rep/rank/goodwill from that impoverished proxy, clobbering everything the peer
   earned through quests, tasks, donations, etc.
2. On reload/rejoin the peer's actor is recreated at its fresh-default rank, and a
   stale value could be reported up and overwrite the persisted one.
3. Even with correct values, the PDA ranking row stayed at `#9999 Rookie 15`
   because the engine renders that row once and never re-reads it.

## Authority model

Rank/rep/goodwill are split by **who can actually compute the value**:

| Axis | Authority | Why |
|---|---|---|
| **Goodwill** (faction relations) | **Host** | Combat goodwill is computed on the host proxy (host owns the NPCs); quest goodwill is host-broadcast. The peer can't derive it. |
| **Rank & Reputation** | **Peer** (host persists) | A *recorded* scalar (engine `character_rank`/`character_reputation`, **not** recomputed from stats on load — see `game_statistics.save_state`). The peer accumulates the complete value on its own actor: kill credit is **host-forwarded** (see below — the local mirror cascade cannot run), plus ~20 local `game_statistics` sources (tasks_completed, donations, pdas_delivered, …) the host never sees. |

Key consequence: trying to make the host-side proxy the canonical rank/rep
accumulator is futile — it can't see the peer's local earnings. The peer owns the
live value; the host only **persists** it.

## Goodwill (host-authored)

- Combat cascade already lands on the proxy (`xrr_rpc_npc_hit`).
- Quest rewards now also land on the proxy: `rpc_quest_reward` →
  `xrr_proxy_apply_quest_goodwill(gw_blob)` parses `"community:delta,…"` and applies
  `ChangeCommunityGoodwill(idx, proxy_id, delta)` to every connected proxy.
- `RELATION_SYNC` carries **goodwill only** now (`xrr_handle_relation_sync`); it no
  longer touches rank/rep, so it can't clobber the peer's live progression.
- Persisted via `snapshot_proxy_relations` (community + personal goodwill) into
  PeerDb; restored via `restore_proxy_relations` on spawn.

## Rank & Reputation — `PEER_PROGRESS` (0x80)

Wire: `s32 rank, s32 rep`. Direction disambiguates intent.

```
peer → host  (report)   xrr_peer_progress_poll(), ~0.5s, change-gated
                        → host stores in PeerDb (save sidecar / rejoin seed)
                        + mirrors onto the proxy (client AND server-entity rank)

host → peer  (restore)  rpc_peer_progress_restore from spawn_peer_proxy
                        → writes persisted rank/rep onto the recreated actor,
                          seeds the report baseline
```

- Cascade rank/rep is **host-forwarded**, not peer-self-credited. This model
  originally assumed the peer's own bullets run the vanilla `rank_kill_points`
  cascade on its local mirror — that stopped being true the same day this model
  landed: the mirror hit relay moved to the top of `CAI_Stalker::Hit` /
  `CBaseMonster::Hit` with an early return (stale-invulnerable-mirror fix), so
  no local hit processing, no local cascade; the mirror's later `Die` does carry
  the host's killer (`NPC_DIED`), and `CEntityAlive::Die` skips the KILL cascade
  for a mirror, so a replayed death grants no engine rank/rep locally. (The PDA
  kill *counters* are peer-authored like every other statistic: the vanilla
  death callbacks see the real killer and count on the peer, as in solo.)
  The cascades are also unforwardable per-event: ATTACK rep is
  granted **per hit**, and the KILL branch (`rank_kill_points` + kill rep) runs
  on the victim's **next update tick** (`KillEntity` is deferred), outside any
  hit-scoped window. So the host forwards the **drift**: `PEER_PROGRESS_DELTA`
  (0xB7) ships `proxy_now − baseline` every ~500 ms (`forward_progress_delta`,
  `xrr_peer_report.cpp`); the peer applies it with the engine setters
  (`ChangeRank/ChangeReputation`, as the cascade does in solo — never through
  `game_statistics.increment_rank`, which GAMMA quarters for Lua-sourced gains)
  and echoes the new total back through
  `PEER_PROGRESS`, whose host write forwards any still-pending drift *first*
  (race-free) and then resets the baseline. The baseline invalidates each proxy
  incarnation (`spawn_peer_proxy`) so restores never read as earned progress.
  Kill counters + the vanilla-parity `killed_stalkers_e/f/n` sub-key (count +
  default rept applied peer-side) still ride `STAT_INCREMENT` from the hit
  relay's lethal branch; `game_statistics.npc_on_death_callback` is wrapped
  (`xrr_patch_common`) to skip avatar killers so the proxy never accrues
  npc-table stat credit the diff would wrongly forward. Bonus of the drift
  design: grenade kills, bleed-outs after the last hit, and fight-help rep all
  credit now — kill *counters* for those paths remain a gap (no death-side
  counter hook yet).
- `snapshot_proxy_relations` no longer reads rep/rank (PEER_PROGRESS owns PeerDb's
  rank/reputation). `snapshot_all_proxy_relations()` runs before `peer_db().save()`
  so a mid-session save is current.

### Race guards

- **Reload/rejoin clobber**: the actor is recreated at fresh-default rank. The
  report poll is gated on an **actor-identity check** (`PeerReporter::armed()` in
  `sync/xrr_peer_report.cpp`): when `Actor()` is a new CObject, reporting disarms
  until the host's RESTORE re-seeds the baseline (`seed()` records the restored actor
  ptr, so poll-first / restore-first orderings both converge). Reset on `end_session`
  via `xrr_peer_report_session_reset()`.

## PDA ranking display

The peer's `pda.calculate_rankings` is overridden to request the leaderboard from
the host (`RANKING_REQUEST` → host `on_ranking_request` builds top-N from its stalker
list and computes the peer's place → `RANKING_RESPONSE`). The values were correct,
but the row was stale because of an **engine render-once behaviour**:

> `CUIRankingsCoC::Update` only calls `coc_rankings_set_name`/`set_description` when a
> row first transitions into the scroll list (`if (!ParentHasMe())`). Once shown it is
> never re-queried; `can_show=false` removes the row, `true` re-adds and re-queries.

The actor's forced-slot row got added on the very first frame the tab opened — before
the host reply (`place=9999`) and before the rank restore (`Rookie 15`) — and froze.

Fix (`xrr_patch_pda.script` `coc_rankings_can_show`): hide the forced slot until a
reply has arrived (`_ranking_got_reply`); on each `on_ranking_response`, set
`_forced_dirty` so `can_show` returns false for one frame (drop the stale row), then
true (re-add with the current place + live rank).

Two SE-rank notes: the host mirrors the proxy's rank/rep onto its **server entity** in
the PEER_PROGRESS handler (the leaderboard reads `se:rank()`), and the peer mirrors its
own client rank/rep onto its SE (`xrr_sync_actor_se_progress`) — the peer never saves,
so without this the SE rank would stay frozen at the spawn value.

> Note: rank **title** bands are huge (`game_relations.ltx`: novice `0–3499`), so a
> climbing rank stays "Rookie" for a long time; judge progress by the number, not the
> title.

## Deferred: kill counts / achievements

The host→peer `STAT_INCREMENT` / `OnStatIncrement` path (`xrr_on_host_npc_death`,
heli `patch_heli_kill_attribution`) is the *wrong direction* under this model and is
effectively dead. It is **left in place** until the peer-authored kill-tracking
replacement is built — to be done in one change so there's no half-state. When that
happens, the NPC-kill **classification** (`killed_stalkers_e/f/n`) and the heli-kill
detection are **features to migrate, not delete**; the peer can derive a victim's
faction from the local mirror NPC's community.
