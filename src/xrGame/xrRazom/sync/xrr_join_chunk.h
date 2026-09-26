#pragma once
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../ai/xrr_ai_broadcast.h"
#include <cstring>

// Splits a [count:u16][entries…] join bulk into self-contained messages. There is
// no terminator chunk: the receiver must apply each message on its own.
struct JoinBulkChunker
{
    XrrWriter w;

    JoinBulkChunker(HSteamNetConnection conn, XrrMsgType type)
        : m_conn(conn), m_type(type)
    {
        begin();
    }

    // Call before writing each entry into w. Flushing before the write lets an
    // oversized entry ship as one large chunk instead of overflowing the next.
    void next_entry()
    {
        if (w.buf.size() > XRR_BULK_CHUNK_BYTES - 256)
            flush();
        ++m_count;
    }

    // Flush the trailing partial chunk; returns the total entry count.
    u32 finish()
    {
        if (m_count > 0)
            flush();
        return m_total;
    }

    u32 total()  const { return m_total; }
    u32 chunks() const { return m_chunks; }

private:
    void begin()
    {
        w.buf.clear();
        w.w_u16(0);   // count placeholder, patched in flush()
        m_count = 0;
    }

    void flush()
    {
        std::memcpy(w.buf.data(), &m_count, 2);
        XrrRpcDispatcher::send_reliable(m_conn, m_type, w.buf);
        m_total += m_count;
        ++m_chunks;
        begin();
    }

    HSteamNetConnection m_conn;
    XrrMsgType          m_type;
    u16                 m_count  = 0;
    u32                 m_total  = 0;
    u32                 m_chunks = 0;
};
