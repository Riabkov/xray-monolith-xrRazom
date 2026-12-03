#!/usr/bin/env python3
"""Dump an xrRazom .xrr_peers save sidecar as JSON (read-only).

The sidecar sits next to the host's save in appdata/savedgames/ as
<save name>.xrr_peers and holds every co-op peer's character: equipment,
inventory, position, money, relations, stats, and their script storage.

Usage:
    python xrr_peers_dump.py "path/to/save.xrr_peers"            # JSON to stdout
    python xrr_peers_dump.py save.xrr_peers -o out.json
    python xrr_peers_dump.py save.xrr_peers --raw-blobs          # keep pstor/mdata as hex

Supports sidecar versions 9..19 (the same range the game loads).
Format source: src/xrGame/xrRazom/player/xrr_peer_db.cpp, XrrPeerDb::save/load.
"""
import argparse
import json
import struct
import sys

MAGIC = 0x52525058
VERSION_MIN, VERSION_MAX = 9, 20
HOST_SEAT_TAG = 0x54414553  # "SEAT"
UNSET_U8 = 0xFF  # XRR_WPN_MODE_UNSTATED / XRR_PALETTE_NONE

ITEM_PLACE = {0: "undefined", 1: "slot", 2: "belt", 3: "ruck"}

# Tags of the typed-value codec used for pstor / m_data values
# (src/xrGame/xrRazom/sync/xrr_pstor_types.h, xrr_pstor_serialize.cpp).
PSTOR_NIL, PSTOR_BOOL, PSTOR_NUMBER, PSTOR_STRING, PSTOR_TABLE = range(5)


def decode_text(b):
    try:
        return b.decode("utf-8")
    except UnicodeDecodeError:
        return b.decode("cp1251", errors="replace")


class Reader:
    def __init__(self, data):
        self.data = data
        self.pos = 0

    def eof(self):
        return self.pos >= len(self.data)

    def _unpack(self, fmt):
        size = struct.calcsize(fmt)
        if self.pos + size > len(self.data):
            raise EOFError(f"unexpected end of file at offset {self.pos}")
        v = struct.unpack_from(fmt, self.data, self.pos)
        self.pos += size
        return v[0] if len(v) == 1 else v

    def u8(self):  return self._unpack("<B")
    def s8(self):  return self._unpack("<b")
    def u16(self): return self._unpack("<H")
    def u32(self): return self._unpack("<I")
    def s32(self): return self._unpack("<i")
    def u64(self): return self._unpack("<Q")
    def f32(self): return self._unpack("<f")
    def f64(self): return self._unpack("<d")
    def vec3(self): return list(self._unpack("<3f"))

    def raw(self, n):
        if self.pos + n > len(self.data):
            raise EOFError(f"unexpected end of file at offset {self.pos}")
        b = self.data[self.pos:self.pos + n]
        self.pos += n
        return b

    def stringZ(self):
        end = self.data.find(b"\0", self.pos)
        if end < 0:
            raise EOFError(f"unterminated string at offset {self.pos}")
        s = self.data[self.pos:end]
        self.pos = end + 1
        return decode_text(s)


def decode_value(r):
    """One tagged pstor value -> Python object."""
    tag = r.u8()
    if tag == PSTOR_NIL:
        return None
    if tag == PSTOR_BOOL:
        return r.u8() != 0
    if tag == PSTOR_NUMBER:
        v = r.f64()
        return int(v) if v.is_integer() and abs(v) < 2**53 else v
    if tag == PSTOR_STRING:
        return decode_text(r.raw(r.u16()))
    if tag == PSTOR_TABLE:
        n = r.u16()
        out = {}
        for _ in range(n):
            k = decode_value(r)
            out[str(k)] = decode_value(r)
        return out
    raise ValueError(f"unknown pstor tag {tag}")


def decode_blob(b, raw):
    if raw:
        return b.hex()
    try:
        r = Reader(b)
        v = decode_value(r)
        if not r.eof():
            raise ValueError("trailing bytes")
        return v
    except (ValueError, EOFError):
        return {"__undecoded_hex": b.hex()}


def read_bucket(r, raw):
    out = {}
    for _ in range(r.u16()):
        k = r.stringZ()
        out[k] = decode_blob(r.raw(r.u16()), raw)
    return out


def read_item(r, version):
    item = {
        "peer_item_id": r.u32(),
        "section": r.stringZ(),
        "count": r.u16(),
        "condition": r.f32(),
        "ammo_elapsed": r.u16(),
        "ammo_type": r.u8(),
        "addon_state": r.u8(),
        "slot": r.u8(),
    }
    place = r.u8()
    item["place"] = ITEM_PLACE.get(place, place)
    item["remaining_uses"] = r.u8()
    item["upgrades"] = [r.stringZ() for _ in range(r.u8())]
    item["se_data_hex"] = r.raw(r.u16()).hex() if r.u8() else None
    gl = r.u8()
    # underbarrel grenade launcher, packed (type << 6 | count)
    item["gl_grenades"] = {"type": gl >> 6, "count": gl & 0x3F}
    if version >= 15:
        # which optic the scope bit means (CWeapon::m_cur_scope)
        item["scope_index"] = r.u8()
    if version >= 18:
        item["fire_mode"] = optional_u8(r)
        item["gl_mode"] = optional_u8(r)
    if version >= 20:
        # the scope list entry scope_index names; empty without a scope
        item["scope_section"] = r.stringZ()
    return item


def optional_u8(r):
    v = r.u8()
    return None if v == UNSET_U8 else v


def read_peer(r, version, raw):
    p = {
        "nickname": r.stringZ(),
        # a Steam id is ~57 bits: as a string it survives JSON readers that use doubles
        "netid": str(r.u64()),
        "faction": r.stringZ(),
        "visual": r.stringZ(),
        "armor_section": r.stringZ(),
        "helmet_section": r.stringZ(),
        "detector_section": r.stringZ(),
        # v16 dropped the field from the middle of the record
        **({"torch_section": r.stringZ()} if version < 16 else {}),
        "weapon_section": r.stringZ(),
        "active_slot": r.u8(),
        "addon_state": r.u8(),
        # v18 moved the active weapon's modes into each item
        **({"fire_mode": r.s8(), "gl_mode": r.u8()} if version < 18 else {}),
        "last_level": r.stringZ(),
        "last_pos": r.vec3(),
        "last_yaw": r.f32(),
        "last_aim_yaw": r.f32(),
        "health": r.f32(),
        "radiation": r.f32(),
        "money": r.u32(),
        "quick_slots": [r.stringZ() for _ in range(4)],
        "has_character": r.u8() != 0,
    }
    p["inventory"] = [read_item(r, version) for _ in range(r.u16())]
    p["reputation"] = r.s32()
    p["rank"] = r.s32()
    # community_index is the game's community id (order of the communities list)
    p["relation_community"] = [
        {"community_index": r.u8(), "goodwill": r.s32()} for _ in range(r.u16())
    ]
    p["relation_personal"] = [
        {"npc_id": r.u16(), "goodwill": r.s32()} for _ in range(r.u16())
    ]
    p["stats_blob"] = r.stringZ()
    p["condition_blob"] = r.stringZ()
    if version >= 10:
        p["disguise_faction"] = r.stringZ()
    if version >= 11:
        p["vars"] = {r.stringZ(): r.stringZ() for _ in range(r.u16())}
    if version >= 12:
        p["pstor"] = read_bucket(r, raw)
        if version >= 14:
            p["mdata"] = read_bucket(r, raw)
            p["mdata_at"] = r.u64()
        else:
            # v12/v13: one opaque blob, split into keys only by the game on load
            p["mdata_blob_hex"] = r.raw(r.u32()).hex()
    if version >= 13:
        p["last_seen"] = r.u64()  # host game time in ms, 0 = unknown
    if version >= 17:
        p["lights"] = r.u8()  # bit 0 head torch, bit 1 hand light
    if version >= 19:
        p["palette_index"] = optional_u8(r)  # map colour
    return p


def parse(data, raw=False):
    r = Reader(data)
    magic = r.u32()
    if magic != MAGIC:
        raise ValueError(f"bad magic 0x{magic:08X} (expected 0x{MAGIC:08X})")
    version = r.u32()
    if not VERSION_MIN <= version <= VERSION_MAX:
        raise ValueError(f"version {version} outside supported {VERSION_MIN}..{VERSION_MAX}")
    count = r.u32()
    peers = [read_peer(r, version, raw) for _ in range(count)]
    result = {"version": version, "peers": peers}
    # present only when the host saved in a passenger seat
    if len(data) - r.pos >= 7 and struct.unpack_from("<I", data, r.pos)[0] == HOST_SEAT_TAG:
        r.u32()
        result["host_seat"] = {"car_id": r.u16(), "seat": r.u8()}
    if not r.eof():
        result["trailing_bytes"] = len(data) - r.pos
    return result


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("file", help="path to a .xrr_peers file")
    ap.add_argument("-o", "--output", help="write JSON here instead of stdout")
    ap.add_argument("--raw-blobs", action="store_true",
                    help="leave pstor/mdata values as hex instead of decoding them")
    args = ap.parse_args()

    with open(args.file, "rb") as f:
        result = parse(f.read(), args.raw_blobs)

    text = json.dumps(result, indent=2, ensure_ascii=False)
    if args.output:
        with open(args.output, "w", encoding="utf-8") as f:
            f.write(text)
    else:
        sys.stdout.reconfigure(encoding="utf-8")
        print(text)


if __name__ == "__main__":
    main()
