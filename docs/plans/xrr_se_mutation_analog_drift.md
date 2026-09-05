# The se_object mutation channel and analog drift: a shape gate, not an exact one

Triage + fix (2026-09-05). Status: **GAMMA-verified**, host + 1 peer. Lands on
`fix/se-mutation-analog-drift`. One structural commit, no mod patch, no wire or protocol
change.

## 1. Symptom

A GAMMA session voiced three lit hideout lamps continuously. Host, 15:02:15 → 15:08:48:

```
[xrRazom][sestore] mutate -> peers: 3 ids (208 bytes)      × 484, at a steady 500 ms
```

The peer applied ~1000 of them, for ids 3996 / 4334 (`placeable_light5`) and 19308
(`placeable_light3`) — one full `clear_se_object_for_id` + rebuild per id per message.

## 2. Root cause: the gate is right, the lamp really is changing

`flush_se_mutations` gates on the crc32 of the captured blob, so a mod that re-writes
*identical* state costs no wire. The lamps defeat it because they are not identical.

`bind_light_furniture.script` (loaded from `G.A.M.M.A. Light Sources Spawner`, a
line-ending-only copy of `245- Hideout Furniture - Aoldri`'s) ends **every** binder update
with `self:save_data()` → `hf_obj_manager.update_data(id, {condition = self.fuel})` →
`se_save_var`, and the line above it is:

```lua
if not self.infinite_fuel then
self.fuel = self.fuel - (time_diff / self.max_duration)
end
```

So `condition` is a continuously decaying double, re-persisted at the binder's update rate.
Serialised as a full 8-byte `PSTOR_NUMBER`, every tick is a new crc. The 500 ms coalescing
window is then the only thing bounding it, at 2 messages/s per lit lamp, forever.

The log's own byte count identifies the payload without guessing. An entry is
`u16 id` + `u16 len`+section + the flag-gated blob field (`u8` + `u16 len`), and the blob is
`u16 count` + per key (`u16 len`+key, then a tagged pstor value: NUMBER 1+8, BOOL 1+1,
STRING 1+2+n, TABLE 1+2+pairs); the batch header adds 4. `hf_data = {is_on, condition}`
solves to 68 B/entry — 72 B for one id, 208 B for three, exactly the logged sizes. Adding
`is_world_obj` would make three ids 259 B, so these lamps are **player-placed**, not
`hf_map_objects` world objects: `infinite_fuel` is false and the fuel is genuinely burning.

## 3. Classification: general gap

Not one mod. The same session shows `placeable_artifact_harvester` (`470- Gadgets for
Hideout Furniture`) doing `set_data(obj_id, { last_time_sec = now_sec })` every update — a
monotonic clock stamp, same failure by a different field. `placeable_furniture.script`
persists `{condition = item:condition()}` on the same carrier.

The class is **"a mod binder recomputes an analog scalar every update and persists it
through `se_save_var`"**, and it is wide: any hideout fixture with fuel, charge, wear or a
timer. A per-mod patch would need one per binder and would fight each mod's own
persistence, so per CLAUDE.md's triage this is a gap fix in xrRazom proper.

The deciding observation is that such a scalar is **not host state at all in any useful
sense**: both machines run the same binder off the same synced clock, so the receiver
re-derives it. `xrr_patch_hideout_furniture` already records the sharper version — the lamp
binder caches `fuel` at `__init` and never re-reads the replicated `condition`.

## 4. Fix: gate on shape, not on bytes

A second per-id crc over the blob's **shape** — every byte except the magnitude of numbers
that are *values*. A number used as a table **key** is identity, not magnitude, and is
hashed whole.

| new capture vs last sent | meaning | action |
| --- | --- | --- |
| byte-identical | nothing moved | skip (unchanged) |
| shape differs | a key, string, bool, table size, or numeric key moved — state the receiver cannot re-derive | send on this flush, as before |
| only magnitudes differ | analog drift — or a discrete numeric write, which reads the same | hold to a 10 s heartbeat, **re-arm the id** |

The re-arm is what keeps the hold from becoming a silent drop: the dirty set is cleared per
flush, so an id merely let go would wait on the mod's *next* write, and a binder whose last
write was the drifting one would leave the peer stale until a rejoin.

- `pstor_copy_value_shape` — `sync/xrr_pstor_serialize.cpp`, beside the reader, so a
  format change is one file to edit.
- `xrr_se_blob_shape_crc` — `sync/xrr_item_se_data.cpp`, which owns the blob framing. A
  blob that does not parse falls back to a crc over the whole thing, degrading the gate to
  today's byte equality rather than to silence.
- The gate — `flush_se_mutations` in `sync/xrr_world_seed.cpp`; `s_se_last_crc` becomes
  `s_se_last_sent` carrying `{crc, shape_crc, ms}`.

**Why not a chatter-throttle.** Rate-limiting an id by how often it changes is half the
code, but a lamp writing every tick is *always* in hold-down, so a toggle would inherit the
throttle period. The 500 ms window exists precisely so a toggle the player can see is
prompt. Gating on shape keeps that and throttles only what the peer re-derives anyway.

**Accepted cost.** A discrete numeric write — an entity id, a reset to a sentinel — reads
on the wire exactly like drift, so it inherits up to 10 s of latency. Nothing is ever
dropped; the heartbeat is the convergence bound.

The hold is measured from the id's last **send**, so the cost falls only where a binder
writes every update: `bind_trading_computer`'s `{ last_trader_id = <id> }` is player-driven
on a wrapper with no per-update write, so it is already past the heartbeat and prompt. The
harvester does pay. `clear_active` and `set_active` are safe as claimed, writing
`artifact_section` (a string) alongside their numbers, but the "artifact becomes inert" edge
writes only `artifact_condition` and `progress_sec`, inside the `last_time_sec` stream that
keeps the id's send fresh — one heartbeat late.

**No cheap discriminator exists.** "Hash integral numbers whole" separates identity from
drift only until you read the exemplar: `get_time_elapsed()` is
`game.get_game_time():diffSec(...)`, whole seconds, so the harvester's own clock stamp is
integral and the heuristic restores the regression this fixes. Telling the two apart needs
the last-sent blob per id and a positional walk — a different gate, not a tightening.

Held ids are still captured every 500 ms; capture is a small Lua table walk, and the wire
and the peer's clear-and-rebuild are what this removes.

## 5. Verification

GAMMA host (`D:\Anomaly`) + peer, 2026-09-05 17:01, attributed by each log's own
`steam init context: cwd=` line. Lamps in scope 17:01:19–17:01:57; **11** host flushes,
against 484 in 393 s before.

| id | sends | intervals |
| --- | --- | --- |
| 3996, 19308 | 5 each | 9.8, 8.1, 10.2, 10.3 s |
| 4334 | 6 | 9.8, 8.1, 9.2, **1.5**, 10.2 s |
| 3998 (harvester) | 3 | 10.2, 10.2 s |
| 6087, 50950 (pegboards) | 1 each | baseline, then silent |

Per lamp: ~1.2 s apart → the 10 s heartbeat, a ~6× cut (the pre-fix rate was 0.85/s per
lamp, not the full 2/s the window allows). 4334's **1.5 s** send is the discrete path
firing — its shape actually changed, so it did not wait; the 8.1 s intervals shared by all
three lamps are the same thing happening to them together. No `![xrRazom][sestore]` line,
no `TRUNCATED`, no `mutation gave up`/`dropped`, no stack trace on either machine.

The wire format and the walker were also modelled independently before the run: the model
reproduces the 72 B / 208 B entry sizes and confirms fuel drift and the harvester clock
hash alike, while a lamp switching off, a key appearing, a string changing and a numeric
table key moving all hash differently.

## 6. Not covered

`docs/gamma/SUPPORT_STATUS.md` is generated and its follow-up findings are scoped to the
2026-08-12 re-verdict pass, so this finding is not filed there; `BLOCKER_PLAN.md`'s bar is
the crash/join class, which this is not. If the support inventory is regenerated, the class
in §3 is worth carrying into it.
