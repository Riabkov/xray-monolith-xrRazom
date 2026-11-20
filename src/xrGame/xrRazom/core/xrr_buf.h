#pragma once
#include <cstring>

// Minimal little-endian binary writer/reader for xrRazom wire messages.

// A borrowed wire string slice, not NUL-terminated.
struct XrrStrView { const char* ptr; u16 len; };

struct XrrWriter
{
    xr_vector<u8> buf;

    void w_u8  (u8    v) { buf.push_back(v); }
    void w_bool(bool  v) { buf.push_back(v ? 1u : 0u); }
    void w_u16 (u16   v) { w_u8(u8(v)); w_u8(u8(v >> 8)); }
    void w_u32 (u32   v) { w_u16(u16(v)); w_u16(u16(v >> 16)); }
    void w_u64 (u64   v) { w_u32(u32(v)); w_u32(u32(v >> 32)); }
    void w_f32 (float v) { u32 bits; memcpy(&bits, &v, 4); w_u32(bits); }
    void w_f64 (double v) { u64 bits; memcpy(&bits, &v, 8); w_u64(bits); }
    void w_str (pcstr s) {
        u16 len = s ? static_cast<u16>(strlen(s)) : 0;
        w_u16(len);
        const auto* b = reinterpret_cast<const u8*>(s);
        buf.insert(buf.end(), b, b + len);
    }
    // Same null contract as the pcstr overload: a null ptr writes an empty string.
    void w_str (const XrrStrView& s) {
        const u16 len = s.ptr ? s.len : u16(0);
        w_u16(len);
        const auto* b = reinterpret_cast<const u8*>(s.ptr);
        buf.insert(buf.end(), b, b + len);
    }
    void w_raw (const void* data, u16 len) {
        const auto* b = reinterpret_cast<const u8*>(data);
        buf.insert(buf.end(), b, b + len);
    }
    void w_s32 (s32   v) { w_u32(static_cast<u32>(v)); }
    void w_i16 (s16   v) { w_u16(static_cast<u16>(v)); }
    void w_float_q8(float a, float mn, float mx) {
        float q = (a - mn) / (mx - mn);
        if (q < 0.f) q = 0.f; if (q > 1.f) q = 1.f;
        w_u8(static_cast<u8>(iFloor(q * 255.f + 0.5f)));
    }
    void w_float_q16(float a, float mn, float mx) {
        float q = (a - mn) / (mx - mn);
        if (q < 0.f) q = 0.f; if (q > 1.f) q = 1.f;
        w_u16(static_cast<u16>(iFloor(q * 65535.f + 0.5f)));
    }
    void w_vec3(const Fvector& v) { w_f32(v.x); w_f32(v.y); w_f32(v.z); }
    void w_quat(const Fquaternion& q) { w_f32(q.x); w_f32(q.y); w_f32(q.z); w_f32(q.w); }
    void w_quat_q8(const Fquaternion& q) {
        w_float_q8(q.x, -1.f, 1.f); w_float_q8(q.y, -1.f, 1.f);
        w_float_q8(q.z, -1.f, 1.f); w_float_q8(q.w, -1.f, 1.f);
    }
    void w_quat_q16(const Fquaternion& q) {
        w_float_q16(q.x, -1.f, 1.f); w_float_q16(q.y, -1.f, 1.f);
        w_float_q16(q.z, -1.f, 1.f); w_float_q16(q.w, -1.f, 1.f);
    }
};

template <size_t N>
inline void xrr_copy_strview(char (&dst)[N], const XrrStrView& sv)
{
    static_assert(N > 0, "destination buffer must have room for the NUL");
    const size_t n = sv.len < N - 1 ? sv.len : N - 1;
    std::memcpy(dst, sv.ptr, n);
    dst[n] = '\0';
}

// shared_str::c_str() is NULL for a never-set value, which std::string construction does not absorb.
inline xr_string xrr_wire_str(pcstr s) { return s ? xr_string(s) : xr_string(); }

// The view borrows s: it must outlive the write that consumes it.
inline XrrStrView xrr_str_view(pcstr s)
{
    return XrrStrView{ s ? s : "", s ? static_cast<u16>(strlen(s)) : u16(0) };
}

// A failed read latches `ok`, but later reads may still return live bytes:
// check good() before trusting any field of the record.
struct XrrReader
{
    const u8* cursor;
    const u8* end;
    bool      ok = true;

    XrrReader(const u8* data, size_t size) : cursor(data), end(data + size) {}

    u8   r_u8()   { if (cursor >= end) { ok = false; return 0; } return *cursor++; }
    bool r_bool() { return r_u8() != 0; }
    u16  r_u16()  { u16 lo = r_u8(); u16 hi = r_u8(); return lo | u16(hi << 8); }
    u32  r_u32()  { u32 lo = r_u16(); return lo | (u32(r_u16()) << 16); }
    u64  r_u64()  { u64 lo = r_u32(); return lo | (u64(r_u32()) << 32); }
    float r_f32() { u32 bits = r_u32(); float v; memcpy(&v, &bits, 4); return v; }
    double r_f64() { u64 bits = r_u64(); double v; memcpy(&v, &bits, 8); return v; }
    XrrStrView r_str() {
        u16 len = r_u16();
        if (!ok || len > size_t(end - cursor)) { ok = false; return {"", 0}; }
        XrrStrView sv{ reinterpret_cast<const char*>(cursor), len };
        cursor += len;
        return sv;
    }
    void r_raw(void* dst, u32 len) {
        if (!ok || len > size_t(end - cursor)) { ok = false; return; }
        memcpy(dst, cursor, len);
        cursor += len;
    }
    s32 r_s32() { return static_cast<s32>(r_u32()); }
    s16 r_i16() { return static_cast<s16>(r_u16()); }
    XrrStrView r_str_raw(u32 len) {
        // Bound against the remaining size: a wire-controlled `cursor + len` can wrap on Win32.
        if (!ok || len > size_t(end - cursor)) { ok = false; return {"", 0}; }
        XrrStrView sv{ reinterpret_cast<const char*>(cursor), static_cast<u16>(len) };
        cursor += len;
        return sv;
    }
    float r_float_q8(float mn, float mx) {
        return mn + (r_u8() / 255.f) * (mx - mn);
    }
    float r_float_q16(float mn, float mx) {
        return mn + (r_u16() / 65535.f) * (mx - mn);
    }
    // Separate statements keep the component reads in wire order.
    Fvector r_vec3() {
        Fvector v; v.x = r_f32(); v.y = r_f32(); v.z = r_f32(); return v;
    }
    Fquaternion r_quat() {
        Fquaternion q; q.x = r_f32(); q.y = r_f32(); q.z = r_f32(); q.w = r_f32(); return q;
    }
    Fquaternion r_quat_q8() {
        Fquaternion q;
        q.x = r_float_q8(-1.f, 1.f); q.y = r_float_q8(-1.f, 1.f);
        q.z = r_float_q8(-1.f, 1.f); q.w = r_float_q8(-1.f, 1.f);
        return q;
    }
    Fquaternion r_quat_q16() {
        Fquaternion q;
        q.x = r_float_q16(-1.f, 1.f); q.y = r_float_q16(-1.f, 1.f);
        q.z = r_float_q16(-1.f, 1.f); q.w = r_float_q16(-1.f, 1.f);
        return q;
    }
    size_t remaining() const { return size_t(end - cursor); }
    // No read has failed, not "bytes remain": a fully consumed reader is still good.
    // Use remaining() to ask whether more data follows.
    bool good() const { return ok && cursor <= end; }
};
