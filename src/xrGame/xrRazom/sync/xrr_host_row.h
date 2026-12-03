#pragma once
#include "../core/xrr_buf.h"

class CSE_Abstract;
class CSE_ALifeDynamicObject;
class CALifeSimulator;

// One host row as the wire carries it: u16 id, u16 len + Spawn_Write(TRUE),
// u16 len + UPDATE_Write, the se blob field, then the flags (xrr_host_row_write_flags).
// The views point into the message buffer.
struct XrrHostRow
{
    u16           id = 0;
    XrrStrView    spawn{};
    XrrStrView    update{};
    xr_vector<u8> blob;
    u8            flags = 0;   // client-only XRR_ROW_*, never XRR_ROW_SCOPE
    xr_string     scope_section;   // queued with the flags (xrr_queue_row_flags)
};

// The record's m_cur_scope is a position in the host's scope list, so a weapon whose index
// names a section adds XRR_ROW_SCOPE and the section (xrr_write_scope_section) after the
// u8 flags. False when it wrote a bare 0.
bool xrr_host_row_write_flags(XrrWriter& writer, u8 flags, CSE_Abstract* se);
// Consumes XRR_ROW_SCOPE and its section. False on overrun.
bool xrr_host_row_read_flags(XrrReader& rd, u8& flags, xr_string& scope_section);

// False on overrun.
bool xrr_host_row_read(XrrReader& rd, XrrHostRow& row);

// An unregistered entity built from the row, or nullptr.
CSE_ALifeDynamicObject* xrr_host_row_create(const XrrHostRow& row);

// Reads the row onto `se` when section, id and parent match. The story id and the
// graph vertex stay, since registries index them.
bool xrr_host_row_read_in_place(const XrrHostRow& row, CSE_ALifeDynamicObject* se);

void xrr_host_row_discard(CSE_ALifeDynamicObject* se);

void xrr_host_row_store_blob(u16 id, const xr_vector<u8>& blob);

// xrr_claim_host_id for a row, which also drops a story id this peer already holds
// from the row. nullptr when the id is ready, else the reason.
pcstr xrr_host_row_claim_id(CALifeSimulator* alife, CSE_ALifeDynamicObject* obj,
                            bool spawns_online = false);

// The claim's reason is transient: retry later rather than drop the row.
bool xrr_host_row_claim_waits(pcstr why);

// After a successful claim, same tick: nothing may allocate the id in between.
void xrr_host_row_register(CALifeSimulator* alife, CSE_ALifeDynamicObject* obj);
