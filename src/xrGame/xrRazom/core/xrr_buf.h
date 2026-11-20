#pragma once
#include <cstring>

// Minimal little-endian binary writer/reader for xrRazom wire messages.

// A borrowed wire string slice, not NUL-terminated.
struct XrrStrView { const char* ptr; u16 len; };

struct XrrWriter
{
    xr_vector<u8> buf;

    void w_u8  (u8    value) { buf.push_back(value); }
    void w_bool(bool  value) { buf.push_back(value ? 1u : 0u); }
    void w_u16 (u16   value) { w_u8(u8(value)); w_u8(u8(value >> 8)); }
    void w_u32 (u32   value) { w_u16(u16(value)); w_u16(u16(value >> 16)); }
    void w_u64 (u64   value) { w_u32(u32(value)); w_u32(u32(value >> 32)); }
    void w_f32 (float value) { u32 bits; memcpy(&bits, &value, 4); w_u32(bits); }
    void w_f64 (double value) { u64 bits; memcpy(&bits, &value, 8); w_u64(bits); }
    void w_str (pcstr text) {
        u16 len = text ? static_cast<u16>(strlen(text)) : 0;
        w_u16(len);
        const auto* bytes = reinterpret_cast<const u8*>(text);
        buf.insert(buf.end(), bytes, bytes + len);
    }
    // Same null contract as the pcstr overload: a null ptr writes an empty string.
    void w_str (const XrrStrView& text) {
        const u16 len = text.ptr ? text.len : u16(0);
        w_u16(len);
        const auto* bytes = reinterpret_cast<const u8*>(text.ptr);
        buf.insert(buf.end(), bytes, bytes + len);
    }
    void w_raw (const void* data, u16 len) {
        const auto* bytes = reinterpret_cast<const u8*>(data);
        buf.insert(buf.end(), bytes, bytes + len);
    }
    void w_s32 (s32   value) { w_u32(static_cast<u32>(value)); }
    void w_i16 (s16   value) { w_u16(static_cast<u16>(value)); }
    void w_float_q8(float value, float mn, float mx) {
        float fraction = (value - mn) / (mx - mn);
        if (fraction < 0.f) fraction = 0.f; if (fraction > 1.f) fraction = 1.f;
        w_u8(static_cast<u8>(iFloor(fraction * 255.f + 0.5f)));
    }
    void w_float_q16(float value, float mn, float mx) {
        float fraction = (value - mn) / (mx - mn);
        if (fraction < 0.f) fraction = 0.f; if (fraction > 1.f) fraction = 1.f;
        w_u16(static_cast<u16>(iFloor(fraction * 65535.f + 0.5f)));
    }
    void w_vec3(const Fvector& vec) { w_f32(vec.x); w_f32(vec.y); w_f32(vec.z); }
    void w_quat(const Fquaternion& quat) { w_f32(quat.x); w_f32(quat.y); w_f32(quat.z); w_f32(quat.w); }
    void w_quat_q8(const Fquaternion& quat) {
        w_float_q8(quat.x, -1.f, 1.f); w_float_q8(quat.y, -1.f, 1.f);
        w_float_q8(quat.z, -1.f, 1.f); w_float_q8(quat.w, -1.f, 1.f);
    }
    void w_quat_q16(const Fquaternion& quat) {
        w_float_q16(quat.x, -1.f, 1.f); w_float_q16(quat.y, -1.f, 1.f);
        w_float_q16(quat.z, -1.f, 1.f); w_float_q16(quat.w, -1.f, 1.f);
    }
};

template <size_t Size>
inline void xrr_copy_strview(char (&dst)[Size], const XrrStrView& sv)
{
    static_assert(Size > 0, "destination buffer must have room for the NUL");
    const size_t count = sv.len < Size - 1 ? sv.len : Size - 1;
    std::memcpy(dst, sv.ptr, count);
    dst[count] = '\0';
}

// shared_str::c_str() is NULL for a never-set value, which std::string construction does not absorb.
inline xr_string xrr_wire_str(pcstr text) { return text ? xr_string(text) : xr_string(); }

// The view borrows text: it must outlive the write that consumes it.
inline XrrStrView xrr_str_view(pcstr text)
{
    return XrrStrView{ text ? text : "", text ? static_cast<u16>(strlen(text)) : u16(0) };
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
    float r_f32() { u32 bits = r_u32(); float value; memcpy(&value, &bits, 4); return value; }
    double r_f64() { u64 bits = r_u64(); double value; memcpy(&value, &bits, 8); return value; }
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
        Fvector vec; vec.x = r_f32(); vec.y = r_f32(); vec.z = r_f32(); return vec;
    }
    Fquaternion r_quat() {
        Fquaternion quat; quat.x = r_f32(); quat.y = r_f32(); quat.z = r_f32(); quat.w = r_f32(); return quat;
    }
    Fquaternion r_quat_q8() {
        Fquaternion quat;
        quat.x = r_float_q8(-1.f, 1.f); quat.y = r_float_q8(-1.f, 1.f);
        quat.z = r_float_q8(-1.f, 1.f); quat.w = r_float_q8(-1.f, 1.f);
        return quat;
    }
    Fquaternion r_quat_q16() {
        Fquaternion quat;
        quat.x = r_float_q16(-1.f, 1.f); quat.y = r_float_q16(-1.f, 1.f);
        quat.z = r_float_q16(-1.f, 1.f); quat.w = r_float_q16(-1.f, 1.f);
        return quat;
    }
    size_t remaining() const { return size_t(end - cursor); }
    // No read has failed, not "bytes remain": a fully consumed reader is still good.
    // Use remaining() to ask whether more data follows.
    bool good() const { return ok && cursor <= end; }
};
