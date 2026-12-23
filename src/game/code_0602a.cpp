// 0x0602a000-0x0602AFFF.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <array>
#include <map>

#include "game/fixed.h"
#include "game/functions.h"
#include "game/poly_writers.h"
#include "game/vfpu.h"
#include "game/wide.h"

namespace spe::game {

namespace poly {

namespace {

struct V3 {
    std::int32_t x, y, z;
};

// The matrix on a stack (the slave's pointer 0x0608a52c, the master's 0x06089edc): three 12-byte rows, the translation
// at +0x24.
std::uint32_t matrix(std::uint32_t pointer) { return G<uint>(pointer).get(); }

// mac.l over a row: the middle 32 bits of the 64-bit sum (the MAC wraps at 64 bits with S = 0).
std::int32_t row_dot(std::uint32_t m, std::uint32_t row, const V3& v) {
    std::uint64_t sum = 0;
    sum += std::uint64_t(std::int64_t(v.x) * G<int>(m + 12 * row).get());
    sum += std::uint64_t(std::int64_t(v.y) * G<int>(m + 12 * row + 4).get());
    sum += std::uint64_t(std::int64_t(v.z) * G<int>(m + 12 * row + 8).get());
    return sh2::mid(std::int64_t(sum));
}

// The matrix (three rows and the translation, 12 words) copied once per walk: the writers never write the matrix stack.
struct Mat {
    std::int32_t k[12];
};
inline Mat load_mat(std::uint32_t m) {
    Mat r;
    for (std::uint32_t i = 0; i < 12; ++i) r.k[i] = G<int>(m + 4 * i).get();
    return r;
}
inline std::int32_t row_dot(const Mat& m, std::uint32_t row, const V3& v) {
    return sh2::mac3(v.x, m.k[3 * row], v.y, m.k[3 * row + 1], v.z, m.k[3 * row + 2]);
}

std::int32_t dot3(const V3& a, const V3& b) {
    std::uint64_t sum = 0;
    sum += std::uint64_t(std::int64_t(a.x) * b.x);
    sum += std::uint64_t(std::int64_t(a.y) * b.y);
    sum += std::uint64_t(std::int64_t(a.z) * b.z);
    return sh2::mid(std::int64_t(sum));
}

V3 load3(std::uint32_t a) { return {G<int>(a).get(), G<int>(a + 4).get(), G<int>(a + 8).get()}; }
void store3(std::uint32_t a, const V3& v) {
    G<int>(a) = v.x;
    G<int>(a + 4) = v.y;
    G<int>(a + 8) = v.z;
}

// A vertex by index: 12-byte vertices are three longwords; 6-byte ones are three shorts shifted up 11 bits, widened
// into the scratch buffer first (the transform reads them from there).
V3 fetch(bool short_vertices, std::uint32_t scratch, std::uint32_t vertices, std::int32_t index) {
    if (!short_vertices) return load3(vertices + std::uint32_t(index) * 12u);
    const std::uint32_t a = vertices + std::uint32_t(index) * 6u;
    const V3 v{std::int32_t(std::uint32_t(std::int32_t(G<short>(a).get())) << 11),
               std::int32_t(std::uint32_t(std::int32_t(G<short>(a + 2).get())) << 11),
               std::int32_t(std::uint32_t(std::int32_t(G<short>(a + 4).get())) << 11)};
    store3(scratch, v);
    return v;
}

// The back-face test of a record: its normal rotated by the matrix (no translation) is stored at `normal`; the record
// is kept when the dot product of the first vertex in camera space with it is positive.
bool front_facing(const Mat& m, std::uint32_t rec, std::uint32_t normal, const V3& v0) {
    const V3 n0 = load3(rec);
    const V3 n{row_dot(m, 0, n0), row_dot(m, 1, n0), row_dot(m, 2, n0)};
    store3(normal, n);
    return dot3(v0, n) > 0;
}

// The perspective divide on the division unit: q = (0xa0 << 32) / z, then x * q and -y * q (high words).
void project(const V3& c, std::int32_t& sx, std::int32_t& sy) {
    const std::int32_t q = sh2::div64(std::int64_t(0xa0) << 32, c.z);
    sx = sh2::mul_high(c.x, q);
    sy = sh2::mul_high(std::int32_t(0u - std::uint32_t(c.y)), q);
}

// The sort key by mode (the writers' jump tables): 0 the four depths' sum shifted right by two (logical), 1 the
// least, 2 the greatest, 3 the greatest + 0x10000, 4 the greatest + 0xb8000. Entries 5-7 of every table are the bytes
// of the next function (not code), so they stop the run.
std::uint32_t mode_key(std::uint32_t table, unsigned mode, const std::int32_t (&d)[4]) {
    const std::int32_t lo = std::min(std::min(d[0], d[1]), std::min(d[2], d[3]));
    const std::int32_t hi = std::max(std::max(d[0], d[1]), std::max(d[2], d[3]));
    switch (mode) {
    case 0: return (std::uint32_t(d[0]) + std::uint32_t(d[1]) + std::uint32_t(d[3]) + std::uint32_t(d[2])) >> 2;
    case 1: return std::uint32_t(lo);
    case 2: return std::uint32_t(hi);
    case 3: return std::uint32_t(hi) + 0x00010000u;
    case 4: return std::uint32_t(hi) + 0x000b8000u;
    default: unported(table + 4 * mode);
    }
}

// The record's output: the eight screen words at +8..+22, the record's +14 word at +6, the mode word's bits 4-7 at +4,
// the flag at +5; the key's -key >> 12 at 0x0606a4f8[counter]; the counter advances.
void emit(std::uint32_t counter_addr, std::uint32_t out, std::uint32_t rec, const std::int32_t (&xy)[8],
          std::uint8_t flag, std::uint32_t key) {
    if (g_direct) {
        const std::uint32_t slot = G<uint>(counter_addr).get();
        gfx::Poly& p = *poly_slot(slot);
        for (std::uint32_t i = 0; i < 8; ++i) p.xy[i] = std::int16_t(xy[i]);
        p.fade = 0, p.tex = poly_texture(G<ushort>(rec + 14).get(), flag), poly_key(slot, key);
        p.mode = std::uint8_t((G<ushort>(rec + 12).get() >> 4) & 0xf);
        G<uint>(counter_addr) = slot + 1;
        return;
    }
    for (std::uint32_t i = 0; i < 8; ++i) G<ushort>(out + 8 + 2 * i) = std::uint16_t(xy[i]);
    G<ushort>(out + 6) = G<ushort>(rec + 14).get();
    G<byte>(out + 4) = std::uint8_t((G<ushort>(rec + 12).get() >> 4) & 0xf);
    G<byte>(out + 5) = flag;
    const std::uint32_t counter = G<uint>(counter_addr).get();
    G<ushort>(0x0606a4f8 + 2 * counter) = std::uint16_t((0u - key) >> 12);
    G<uint>(counter_addr) = counter + 1;
}

// The screen clip of the four projected points (all four beyond one edge drops the record): left -176, right 176,
// top -127, bottom 81. The cached writers' right test ends with a `bt` to the reject (as 0x06031df4's): x0..x2 at or
// past 176 with x3 short of it drops, all four past it does not. The clipping writers test the right edge properly.
bool on_screen(const std::int32_t (&xy)[8], bool right_clip_literal) {
    const std::int32_t x0 = xy[0], y0 = xy[1], x1 = xy[2], y1 = xy[3];
    const std::int32_t x2 = xy[4], y2 = xy[5], x3 = xy[6], y3 = xy[7];
    if (x0 < -176 && x1 < -176 && x2 < -176 && x3 < -176) return false;
    if (right_clip_literal) {
        if (!(176 > x0) && !(176 > x1) && !(176 > x2) && 176 > x3) return false;
    } else {
        if (!(176 > x0) && !(176 > x1) && !(176 > x2) && !(176 > x3)) return false;
    }
    if (y0 < -127 && y1 < -127 && y2 < -127 && y3 < -127) return false;
    if (!(81 > y0) && !(81 > y1) && !(81 > y2) && !(81 > y3)) return false;
    return true;
}

bool skipped_0x97(std::uint32_t rec) {
    return G<short>(0x0605be36).get() != 0 && G<short>(rec + 14).get() == 0x97;
}

// One record of a cached writer (0x0602abb8 / 0x0602b9e0 and their leaves). False: the record is dropped.
// The modern capture's mirror of a cached writer's 64-entry point cache (game/wide.h): the camera point of each entry
// the projection leaf fills, read where the game's probe hits (the game's entry keeps only the projected point).
std::array<V3, 64>& camera_mirror(std::uint32_t cache) {
    static std::map<std::uint32_t, std::array<V3, 64>> mirrors;
    return mirrors[cache];
}

void corner(wide::Corners& cn, std::uint32_t k, const V3& c) {
    cn.c[k][0] = c.x;
    cn.c[k][1] = c.y;
    cn.c[k][2] = c.z;
}

bool cached_record(const CachedWriter& w, const Mat& m, bool modern, std::array<V3, 64>* mirror, std::uint32_t rec,
                   std::uint32_t vertices, std::int32_t near, std::int32_t (&xy)[8], std::int32_t (&d)[4],
                   bool& screen_drop, wide::Corners& cn) {
    screen_drop = false;
    if (w.skip_0x97 && skipped_0x97(rec)) return false;
    std::uint32_t screen = w.screen, depth = w.depth;
    std::uint32_t ns = 0, nd = 0;  // points and depths written so far (the xy and d the caller reads back)

    // The transform leaf (0x0602ae24 / 0x0602bc7a): depth first; at or behind the near depth drops the record.
    auto transform = [&](std::int32_t addr_index, V3& c) {
        const V3 v = fetch(w.short_vertices, w.scratch, vertices, addr_index);
        c.z = row_dot(m, 2, v) + m.k[11];
        if (c.z <= near) return false;
        c.x = row_dot(m, 0, v) + m.k[9];
        c.y = row_dot(m, 1, v) + m.k[10];
        return true;
    };
    // The cache probe (0x0602aebe / 0x0602bd3c): a hit copies the projected point and depth and skips the vertex.
    auto cache_hit = [&](std::int32_t tag, std::uint32_t k) {
        const std::uint32_t e = w.cache + (std::uint32_t(tag) & 0x3f) * 16;
        const std::int32_t stored = G<int>(e).get();
        if (stored < 0 || stored != tag) return false;
        if (modern && k > 0) corner(cn, k, (*mirror)[std::uint32_t(tag) & 0x3f]);
        const std::int32_t sx = G<int>(e + 4).get(), sy = G<int>(e + 8).get(), dz = G<int>(e + 12).get();
        G<int>(screen) = sx;
        G<int>(screen + 4) = sy;
        screen += 8;
        xy[ns++] = sx, xy[ns++] = sy;
        G<int>(depth) = dz;
        depth += 4;
        d[nd++] = dz;
        return true;
    };
    // The projection leaf (0x0602ae84 / 0x0602bcfc): stores the point, range checks it (x within -400..400, y within
    // -400..200) and fills the cache entry of a point in range.
    auto project_store = [&](std::int32_t tag, const V3& c) {
        G<int>(depth) = c.z;
        depth += 4;
        d[nd++] = c.z;
        std::int32_t sx, sy;
        project(c, sx, sy);
        G<int>(screen) = sx;
        G<int>(screen + 4) = sy;
        screen += 8;
        xy[ns++] = sx, xy[ns++] = sy;
        if (sx > 400 || sx < -400 || sy < -400 || sy > 200) return false;
        const std::uint32_t e = w.cache + (std::uint32_t(tag) & 0x3f) * 16;
        if (modern) (*mirror)[std::uint32_t(tag) & 0x3f] = c;
        G<int>(e) = tag;
        G<int>(e + 4) = sx;
        G<int>(e + 8) = sy;
        G<int>(e + 12) = c.z;
        return true;
    };

    // The first vertex is always transformed (for the near test and the back-face test), then probed.
    const std::int32_t tag0 = G<short>(rec + 16).get();
    const std::int32_t addr0 = w.short_vertices ? std::int32_t(G<ushort>(rec + 16).get()) : tag0;
    V3 c0;
    if (!transform(addr0, c0)) return false;
    if (modern) corner(cn, 0, c0);
    store3(w.depth, c0);
    if (w.y0_store != 0) G<int>(w.y0_store) = c0.y;
    if ((G<ushort>(rec + 12).get() & 8) == 0 && !front_facing(m, rec, w.normal, c0)) return false;
    if (!cache_hit(tag0, 0) && !project_store(tag0, c0)) return false;
    for (std::uint32_t k = 1; k < 4; ++k) {
        const std::int32_t tag = G<short>(rec + 16 + 2 * k).get();
        if (cache_hit(tag, k)) continue;
        V3 c;
        if (!transform(tag, c)) return false;
        if (modern) corner(cn, k, c);
        if (!project_store(tag, c)) return false;
    }
    if (on_screen(xy, w.right_clip_literal)) return true;
    screen_drop = true;
    return false;
}

// The widescreen capture (game/wide.h): a record a writer dropped at the screen's edges, with its key as the writer
// would have computed it (modes 5-7 are not code: never kept). Reads only.
void side(std::uint32_t counter_addr, std::uint32_t rec, const std::int32_t (&xy)[8], std::uint8_t flag,
          std::uint32_t key_table, const std::int32_t (&d)[4], bool lift, const wide::Corners& cn) {
    const std::uint16_t mode = G<ushort>(rec + 12).get();
    if ((mode & 7u) > 4) return;
    std::uint32_t key = mode_key(key_table, mode & 7u, d);
    if (lift) key += 0x000a0000u;
    wide::dropped(counter_addr == 0x060620d4, G<uint>(counter_addr).get(), xy, mode, G<ushort>(rec + 14).get(), flag,
                  key, cn);
}

// The modern capture (game/wide.h): the corners of the record about to be written at the counter.
void kept_corners(std::uint32_t counter_addr, const wide::Corners& cn) {
    if (wide::modern()) wide::kept(counter_addr == 0x060620d4, G<uint>(counter_addr).get(), cn);
}

// One record of a clipping writer (0x0602a214 / 0x0602bdcc). False: the record is dropped.
bool clipped_record(const ClipWriter& w, const Mat& m, std::uint32_t rec, std::uint32_t vertices, std::int32_t near,
                    std::int32_t (&xy)[8], std::uint32_t& out_addr, bool& screen_drop, wide::Corners& cn) {
    screen_drop = false;
    cn.near_depth = near;
    if (w.skip_0x97 && skipped_0x97(rec)) return false;
    for (std::uint32_t k = 0; k < 4; ++k) {
        const std::int32_t index = std::int32_t(G<ushort>(rec + 16 + 2 * k).get());
        const V3 v = fetch(w.short_vertices, w.scratch, vertices, index);
        if (k == 2 && w.y2_store != 0) G<int>(w.y2_store) = v.y;
        const V3 c{row_dot(m, 0, v) + m.k[9], row_dot(m, 1, v) + m.k[10], row_dot(m, 2, v) + m.k[11]};
        store3(w.camera + 12 * k, c);
        corner(cn, k, c);  // (the whole polygon, before the near clippers move its corners: the modern capture's)
        G<ushort>(w.near_flags + 2 * k) = std::uint16_t(near >= c.z ? 1 : 0);
        if (k == 0 && (G<ushort>(rec + 12).get() & 8) == 0 && !front_facing(m, rec, w.normal, c)) return false;
    }
    std::uint32_t behind = 0;
    for (std::uint32_t k = 0; k < 4; ++k) behind += G<ushort>(w.near_flags + 2 * k).get();
    behind &= 0xffff;
    if (behind == 4) return false;
    // The near clippers by the count of vertices behind the near depth (tables 0x0602a800 / 0x0602c450).
    if (behind == 1) f_060276cc(Ptr<int>(w.camera), Ptr<short>(w.near_flags));
    else if (behind == 2) f_060279b0(Ptr<int>(w.camera), Ptr<short>(w.near_flags));
    else if (behind == 3) f_06029740(Ptr<int>(w.camera), Ptr<short>(w.near_flags));
    // The output record's address is taken here, before the screen clippers (the whole counter, mul.l).
    out_addr = 0x0608ac20u + 24u * G<uint>(w.counter).get();

    for (std::uint32_t k = 0; k < 4; ++k) {
        std::int32_t sx, sy;
        project(load3(w.camera + 12 * k), sx, sy);
        G<int>(w.screen + 8 * k) = sx;
        G<int>(w.screen + 8 * k + 4) = sy;
        // Out of range: x beyond -400..400 or y beyond -400..300.
        G<ushort>(w.range_flags + 2 * k) = std::uint16_t((sx > 400 || sx < -400 || sy > 300 || sy < -400) ? 1 : 0);
    }
    for (std::uint32_t i = 0; i < 8; ++i) xy[i] = G<int>(w.screen + 4 * i).get();
    if (!on_screen(xy, false)) {
        // (the widescreen capture keeps it when every point is in range: the screen clippers never ran on it)
        std::uint32_t out_of_range = 0;
        for (std::uint32_t k = 0; k < 4; ++k) out_of_range += G<ushort>(w.range_flags + 2 * k).get();
        screen_drop = out_of_range == 0;
        return false;
    }
    std::uint32_t outside = 0;
    for (std::uint32_t k = 0; k < 4; ++k) outside += G<ushort>(w.range_flags + 2 * k).get();
    outside &= 0xffff;
    if (outside == 4) return false;
    // The screen clippers by the count of points out of range (tables 0x0602a810 / 0x0602c460).
    if (outside == 1) f_06007e08(Ptr<int>(w.screen), Ptr<short>(w.range_flags));
    else if (outside == 2) f_06022820(Ptr<int>(w.screen), Ptr<short>(w.range_flags));
    else if (outside == 3) f_06022ae0(Ptr<int>(w.screen), Ptr<short>(w.range_flags));
    for (std::uint32_t i = 0; i < 8; ++i) xy[i] = G<int>(w.screen + 4 * i).get();
    return true;
}

#if SPE_GAME_FAST_WH
// cached_record and emit for a run of records, in registers and with the 64-entry cache in host memory. The scratch the
// SH-2 keeps in the image, which nothing else reads, is not written; the records, keys and count are the same.
struct FastVerts {
    const std::uint8_t* base;
    bool shorts;
    V3 get(std::int32_t i) const {
        if (!shorts) {
            const std::uint8_t* p = base + 12 * i;
            return {be32(p), be32(p + 4), be32(p + 8)};
        }
        const std::uint8_t* p = base + 6 * i;
        const auto w = [p](int o) {
            return std::int32_t(std::uint32_t(std::int32_t(std::int16_t(be16(p + o)))) << 11);
        };
        return {w(0), w(2), w(4)};
    }
};
bool fast_front(const Mat& m, const std::uint8_t* rec, const V3& c) {
    const V3 n{be32(rec), be32(rec + 4), be32(rec + 8)};
    return sh2::mac3(c.x, row_dot(m, 0, n), c.y, row_dot(m, 1, n), c.z, row_dot(m, 2, n)) > 0;
}
void fast_emit(std::uint32_t counter_addr, std::uint32_t counter, std::uint32_t out_at, const std::uint8_t* rec,
               std::uint16_t mode, const std::int32_t (&xy)[8], std::uint8_t flag, std::uint32_t key, std::uint32_t fade) {
    if (g_direct) {
        gfx::Poly& p = *poly_slot(counter);
        for (std::uint32_t i = 0; i < 8; ++i) p.xy[i] = std::int16_t(xy[i]);
        p.fade = fade, p.tex = poly_texture(be16(rec + 14), flag), poly_key(counter, key);
        p.mode = std::uint8_t((mode >> 4) & 0xf);
        G<uint>(counter_addr) = counter + 1;
        return;
    }
    fade_slot(counter, fade);
    std::uint8_t* const out = sat::g_wh_base + (out_at & 0xfffffu);
    for (std::uint32_t i = 0; i < 8; ++i) put16(out + 8 + 2 * i, std::uint16_t(xy[i]));
    put16(out + 6, be16(rec + 14));
    out[4] = std::uint8_t((mode >> 4) & 0xf), out[5] = flag;
    put16(sat::g_wh_base + ((0x0606a4f8u + 2 * counter) & 0xfffffu), std::uint16_t((0u - key) >> 12));
    G<uint>(counter_addr) = counter + 1;
}
std::uint32_t run_cached_fast(const CachedWriter& w, const std::uint8_t* recs, const FastVerts verts, std::uint8_t flag,
                              std::int32_t count) {
    struct Entry { std::int32_t tag, x, y, z; };
    static Entry cache[64];
    for (Entry& e : cache) e.tag = -1;
    const std::int32_t near = G<int>(0x06063f08).get();
    const Mat m = load_mat(matrix(w.matrix_ptr));
    const bool skip97 = w.skip_0x97 && G<short>(0x0605be36).get() != 0;
    const std::int32_t lift_at = G<int>(0x06063f54).get();
    std::uint32_t counter = G<uint>(w.counter).get();
    for (const std::uint8_t* rec = recs + 24 * (count - 1); count > 0; --count, rec -= 24) {
        if (skip97 && be16(rec + 14) == 0x97) continue;
        const std::uint16_t mode = be16(rec + 12);
        std::int32_t xy[8], d[4], y0 = 0;
        bool ok = true;
        for (std::uint32_t k = 0; k < 4; ++k) {
            const std::int32_t tag = std::int16_t(be16(rec + 16 + 2 * k));
            Entry& e = cache[std::uint32_t(tag) & 0x3f];
            const bool hit = e.tag >= 0 && e.tag == tag;
            // (The first vertex is transformed even on a hit: the near and back-face tests need it.)
            if (k == 0 || !hit) {
                const V3 v = verts.get(k == 0 && w.short_vertices ? std::int32_t(std::uint16_t(tag)) : tag);
                V3 c;
                c.z = row_dot(m, 2, v) + m.k[11];
                if (c.z <= near) { ok = false; break; }
                c.x = row_dot(m, 0, v) + m.k[9], c.y = row_dot(m, 1, v) + m.k[10];
                if (k == 0) {
                    y0 = c.y;
                    if ((mode & 8) == 0 && !fast_front(m, rec, c)) { ok = false; break; }
                }
                if (!hit) {
                    std::int32_t sx, sy;
                    project(c, sx, sy);
                    if (sx > 400 || sx < -400 || sy < -400 || sy > 200) { ok = false; break; }
                    e = {tag, sx, sy, c.z};
                }
            }
            xy[2 * k] = e.x, xy[2 * k + 1] = e.y, d[k] = e.z;
        }
        if (!ok || !on_screen(xy, w.right_clip_literal)) continue;
        const std::uint32_t fade = g_far_limit ? fade_of(d) : 0;
        if (fade == kFadeGone) continue;
        std::uint32_t key = mode_key(w.key_table, mode & 7u, d);
        if (w.key_lift && lift_at > std::int32_t(std::uint32_t(y0) + 0x20000u)) key += 0x000a0000u;
        fast_emit(w.counter, counter, 0x0608ac20u + 24u * (counter & 0xffffu), rec, mode, xy, flag, key, fade);
        ++counter;
    }
    return counter;
}
// The game's near clippers (0x060276cc, 0x060279b0, 0x06029740, by the count of corners behind) on corners in registers:
// a corner behind goes a tenth of the way towards one in front, again and again, until it is in front too. (All the steps
// towards the same corner at once, by the depth alone: within a hair of the game's repeated products.)
void near_clip(V3 (&c)[4], unsigned bits, unsigned behind, std::int32_t near) {
    const auto pull = [](V3& a, const V3& b) {
        a.x = sh2::fixmul(b.x, 0x1999) + sh2::fixmul(a.x, 0xe666), a.y = sh2::fixmul(b.y, 0x1999) + sh2::fixmul(a.y, 0xe666);
        a.z = sh2::fixmul(b.z, 0x1999) + sh2::fixmul(a.z, 0xe666) + 4;
    };
    const auto all_the_way = [](V3& a, const V3 b, std::int32_t past) {  // until its depth is over `past`
        const float dz = float(a.z - b.z), need = float(past) - float(b.z);
        float f = 0.89999390f;
        for (int n = 0; f * dz <= need && n < 200; ++n) f *= 0.89999390f;
        a.x = b.x + std::int32_t(float(a.x - b.x) * f), a.y = b.y + std::int32_t(float(a.y - b.y) * f), a.z = b.z + std::int32_t(dz * f);
    };
    if (behind == 1) {
        const std::int32_t least = G<int>(0x06063f04).get();
        const unsigned i = bits & 1u ? 0 : bits & 2u ? 1 : bits & 4u ? 2 : 3, next = (i + 1) & 3u, prev = (i + 3) & 3u;
        all_the_way(c[i], c[c[next].z < c[prev].z ? prev : next], least - 1);
    } else if (behind == 2) {
        // (Two side by side, each towards its own neighbour in front; one across from the other: both towards the same.)
        if (bits != 5u && bits != 10u) {
            for (unsigned i = 0; i < 4; ++i)
                if (bits >> i & 1u) all_the_way(c[i], c[bits >> ((i + 1) & 3u) & 1u ? (i + 3) & 3u : (i + 1) & 3u], near);
            return;
        }
        for (unsigned left = bits; left;)
            for (unsigned i = 0; i < 4; ++i) {
                if (!(left >> i & 1u)) continue;
                const unsigned next = (i + 1) & 3u, prev = (i + 3) & 3u;
                pull(c[i], c[bits >> next & 1u ? prev : next]);
                if (c[i].z > near) left &= ~(1u << i);
            }
    } else {
        const unsigned anchor = !(bits & 1u) ? 0 : !(bits & 2u) ? 1 : !(bits & 4u) ? 2 : 3;
        for (unsigned i = 0; i < 4; ++i)
            if (i != anchor) all_the_way(c[i], c[anchor], near);
    }
}
// A record of a clipping writer with its four corners, clipped by the game's own clippers where it must be. False:
// dropped.
bool clipped_one(const ClipWriter& w, const Mat& m, std::int32_t near, const FastVerts& verts, const std::uint8_t* rec,
                 std::uint16_t mode, std::int32_t (&xy)[8], std::int32_t (&d)[4]) {
    V3 c[4];
    unsigned behind = 0, bits = 0;
    for (std::uint32_t k = 0; k < 4; ++k) {
        const V3 v = verts.get(std::int32_t(be16(rec + 16 + 2 * k)));
        c[k] = {row_dot(m, 0, v) + m.k[9], row_dot(m, 1, v) + m.k[10], row_dot(m, 2, v) + m.k[11]};
        if (near >= c[k].z) ++behind, bits |= 1u << k;
        if (k == 0 && (mode & 8) == 0 && !fast_front(m, rec, c[0])) return false;
    }
    if (behind == 4) return false;
    if (behind) near_clip(c, bits, behind, near);
    unsigned outside = 0;
    bits = 0;
    for (std::uint32_t k = 0; k < 4; ++k) {
        project(c[k], xy[2 * k], xy[2 * k + 1]);
        if (xy[2 * k] > 400 || xy[2 * k] < -400 || xy[2 * k + 1] > 300 || xy[2 * k + 1] < -400)
            ++outside, bits |= 1u << k;
    }
    if (!on_screen(xy, false) || outside == 4) return false;
    if (outside) {
        for (std::uint32_t i = 0; i < 8; ++i) G<int>(w.screen + 4 * i) = xy[i];
        for (std::uint32_t k = 0; k < 4; ++k) G<ushort>(w.range_flags + 2 * k) = std::uint16_t((bits >> k) & 1u);
        if (outside == 1) f_06007e08(Ptr<int>(w.screen), Ptr<short>(w.range_flags));
        else if (outside == 2) f_06022820(Ptr<int>(w.screen), Ptr<short>(w.range_flags));
        else f_06022ae0(Ptr<int>(w.screen), Ptr<short>(w.range_flags));
        for (std::uint32_t i = 0; i < 8; ++i) xy[i] = G<int>(w.screen + 4 * i).get();
    }
    for (std::uint32_t k = 0; k < 4; ++k) d[k] = c[k].z;
    return true;
}
std::uint32_t run_clipped_fast(const ClipWriter& w, const std::uint8_t* recs, const FastVerts verts, std::uint8_t flag,
                               std::int32_t count) {
    const std::int32_t near = G<int>(0x06063f08).get();
    const Mat m = load_mat(matrix(w.matrix_ptr));
    const bool skip97 = w.skip_0x97 && G<short>(0x0605be36).get() != 0;
    const std::int32_t lift_at = G<int>(0x06063f54).get();
    std::uint32_t counter = G<uint>(w.counter).get();
    for (const std::uint8_t* rec = recs + 24 * (count - 1); count > 0; --count, rec -= 24) {
        if (skip97 && be16(rec + 14) == 0x97) continue;
        const std::uint16_t mode = be16(rec + 12);
        std::int32_t xy[8], d[4];
        if (!clipped_one(w, m, near, verts, rec, mode, xy, d)) continue;
        const std::uint32_t fade = g_far_limit ? fade_of(d) : 0;
        if (fade == kFadeGone) continue;
        std::uint32_t key = mode_key(w.key_table, mode & 7u, d);
        if (w.key_lift && lift_at > std::int32_t(std::uint32_t(verts.get(std::int32_t(be16(rec + 20))).y) + 0x20000u))
            key += 0x000a0000u;
        fast_emit(w.counter, counter, 0x0608ac20u + 24u * counter, rec, mode, xy, flag, key, fade);
        ++counter;
    }
    return counter;
}

// Both walks with the vector unit (vfpu.h): the corners of a stretch of records, each once, are brought to camera space
// in the game's integers, then projected and tested together.
struct Stretch {
    static constexpr int kRecords = 30;
    const std::uint8_t* rec[kRecords];
    std::uint8_t at[kRecords][4];  // the records' corners in cam and scr
    int n = 0, nv = 0;
    alignas(16) std::int32_t cam[4 * kRecords + 4][4];
    alignas(16) std::int32_t scr[4 * kRecords + 4][4];
    alignas(16) float front[kRecords + 4];
    const void* pair[2 * kRecords + 8];
    struct {
        std::int32_t tag;
        std::uint16_t slot, run;
    } seen[64] = {};
    std::uint16_t run = 0;

    void begin() {
        n = nv = 0;
        if (++run == 0) std::memset(seen, 0, sizeof seen), run = 1;
    }
    template <class Verts>
    void add(const std::uint8_t* r, const Mat& m, const Verts& verts, bool first_unsigned, bool all_unsigned) {
        for (std::uint32_t k = 0; k < 4; ++k) {
            const std::uint16_t word = be16(r + 16 + 2 * k);
            const std::int32_t tag =
                all_unsigned || (first_unsigned && k == 0) ? std::int32_t(word) : std::int32_t(std::int16_t(word));
            auto& e = seen[word & 0x3fu];
            if (e.run != run || e.tag != tag) {
                const V3 v = verts.get(tag);
                std::int32_t* const c = cam[nv];
                c[0] = row_dot(m, 0, v) + m.k[9], c[1] = row_dot(m, 1, v) + m.k[10], c[2] = row_dot(m, 2, v) + m.k[11],
                c[3] = 0x10000;
                e.tag = tag, e.slot = std::uint16_t(nv++), e.run = run;
            }
            at[n][k] = std::uint8_t(e.slot);
        }
        rec[n] = r, pair[2 * n] = cam[at[n][0]], pair[2 * n + 1] = r, ++n;
    }
    void work(const Mat& m, const vec::Points& p) {
        for (int i = nv; i & 3; ++i) std::memcpy(cam[i], cam[0], 16);
        vec::points(cam[0], scr[0], nv, p), vec::face(pair, front, n, m.k);
    }
};
Stretch g_stretch;

std::uint32_t run_cached_vec(const CachedWriter& w, const std::uint8_t* recs, const FastVerts verts, std::uint8_t flag,
                             std::int32_t count) {
    static vec::Points p;
    p.set(G<int>(0x06063f08).get(), 200);
    const Mat m = load_mat(matrix(w.matrix_ptr));
    const bool skip97 = w.skip_0x97 && G<short>(0x0605be36).get() != 0;
    const std::int32_t lift_at = G<int>(0x06063f54).get();
    std::uint32_t counter = G<uint>(w.counter).get();
    Stretch& s = g_stretch;
    for (const std::uint8_t* rec = recs + 24 * (count - 1); count > 0;) {
        s.begin();
        for (; count > 0 && s.n < Stretch::kRecords; --count, rec -= 24)
            if (!(skip97 && be16(rec + 14) == 0x97)) s.add(rec, m, verts, w.short_vertices, false);
        if (!s.n) break;
        s.work(m, p);
        for (int i = 0; i < s.n; ++i) {
            const std::int32_t *a = s.scr[s.at[i][0]], *b = s.scr[s.at[i][1]], *c = s.scr[s.at[i][2]],
                               *e = s.scr[s.at[i][3]];
            const std::int32_t any = a[2] | b[2] | c[2] | e[2], all = a[2] & b[2] & c[2] & e[2];
            if (any & (vec::kNear | vec::kRange) || all & (vec::kLeft | vec::kTop | vec::kBottom)) continue;
            if (w.right_clip_literal ? (a[2] & b[2] & c[2] & ~e[2] & vec::kRight) : (all & vec::kRight)) continue;
            const std::uint8_t* const r = s.rec[i];
            const std::uint16_t mode = be16(r + 12);
            if ((mode & 8) == 0 && !(s.front[i] > 0)) continue;
            const std::int32_t xy[8] = {a[0], a[1], b[0], b[1], c[0], c[1], e[0], e[1]};
            const std::int32_t d[4] = {s.cam[s.at[i][0]][2], s.cam[s.at[i][1]][2], s.cam[s.at[i][2]][2],
                                       s.cam[s.at[i][3]][2]};
            const std::uint32_t fade = g_far_limit ? fade_of(d) : 0;
            if (fade == kFadeGone) continue;
            std::uint32_t key = mode_key(w.key_table, mode & 7u, d);
            if (w.key_lift && lift_at > std::int32_t(std::uint32_t(s.cam[s.at[i][0]][1]) + 0x20000u))
                key += 0x000a0000u;
            fast_emit(w.counter, counter, 0x0608ac20u + 24u * (counter & 0xffffu), r, mode, xy, flag, key, fade);
            ++counter;
        }
    }
    return counter;
}
std::uint32_t run_clipped_vec(const ClipWriter& w, const std::uint8_t* recs, const FastVerts verts, std::uint8_t flag,
                              std::int32_t count) {
    static vec::Points p;
    const std::int32_t near = G<int>(0x06063f08).get();
    p.set(near, 300);
    const Mat m = load_mat(matrix(w.matrix_ptr));
    const bool skip97 = w.skip_0x97 && G<short>(0x0605be36).get() != 0;
    const std::int32_t lift_at = G<int>(0x06063f54).get();
    std::uint32_t counter = G<uint>(w.counter).get();
    Stretch& s = g_stretch;
    for (const std::uint8_t* rec = recs + 24 * (count - 1); count > 0;) {
        s.begin();
        for (; count > 0 && s.n < Stretch::kRecords; --count, rec -= 24)
            if (!(skip97 && be16(rec + 14) == 0x97)) s.add(rec, m, verts, true, true);
        if (!s.n) break;
        s.work(m, p);
        for (int i = 0; i < s.n; ++i) {
            const std::int32_t *a = s.scr[s.at[i][0]], *b = s.scr[s.at[i][1]], *c = s.scr[s.at[i][2]],
                               *e = s.scr[s.at[i][3]];
            const std::int32_t any = a[2] | b[2] | c[2] | e[2], all = a[2] & b[2] & c[2] & e[2];
            const std::uint8_t* const r = s.rec[i];
            const std::uint16_t mode = be16(r + 12);
            if (all & vec::kNear || ((mode & 8) == 0 && !(s.front[i] > 0))) continue;
            std::int32_t xy[8] = {a[0], a[1], b[0], b[1], c[0], c[1], e[0], e[1]};
            std::int32_t d[4] = {s.cam[s.at[i][0]][2], s.cam[s.at[i][1]][2], s.cam[s.at[i][2]][2],
                                 s.cam[s.at[i][3]][2]};
            if (any & (vec::kNear | vec::kRange)) {
                if (!clipped_one(w, m, near, verts, r, mode, xy, d)) continue;
            } else if (all & (vec::kLeft | vec::kRight | vec::kTop | vec::kBottom)) continue;
            const std::uint32_t fade = g_far_limit ? fade_of(d) : 0;
            if (fade == kFadeGone) continue;
            std::uint32_t key = mode_key(w.key_table, mode & 7u, d);
            if (w.key_lift && lift_at > std::int32_t(std::uint32_t(verts.get(std::int32_t(be16(r + 20))).y) + 0x20000u))
                key += 0x000a0000u;
            fast_emit(w.counter, counter, 0x0608ac20u + 24u * counter, r, mode, xy, flag, key, fade);
            ++counter;
        }
    }
    return counter;
}
// ---- The course's models kept ready
// A model (a list of records and its corner table) stands unchanged in work RAM as long as its scene does. At its first use
// it is taken apart into pieces of at most 60 corners and 60 polygons, in the unit's own numbers; from then on a picture
// transforms, projects and tests a piece in one go, and reads of the game's data only what is clipped.
struct ModelPolygon {
    std::uint8_t v[4];   // corners of the piece
    std::uint16_t mode, word;  // the record's +12 and +14
};
struct ModelPiece {
    const float (*corner)[4];
    const vec::Normal* normal;
    const ModelPolygon* poly;
    std::uint16_t corners, polygons;
    std::int32_t last;  // the record of the piece's first polygon (they go down from there)
};
struct Model {
    std::uint32_t records = 0, vertices = 0;
    std::int32_t count = 0;
    std::uint32_t era = 0;
    std::uint16_t piece = 0, pieces = 0;
#ifdef SPE_MODEL_CHECK
    std::uint32_t sum = 0;
#endif
};
struct Models {
    static constexpr int kSlots = 2048, kPieces = 4096;
    static constexpr std::size_t kPool = 1536u << 10;
    Model slot[kSlots];
    ModelPiece piece[kPieces];
    alignas(64) std::uint8_t pool[kPool];
    std::size_t used = 0;
    int models = 0, pieces = 0;
    std::uint32_t era = 1;

#ifdef SPE_MODEL_CHECK
    static std::uint32_t sum_of(const std::uint8_t* r, const FastVerts& v, int n) {
        std::uint32_t h = 1;
        for (int i = 0; i < 24 * n; ++i) h = (h ^ r[i]) * 16777619u;
        for (int i = 0; i < n; ++i)
            for (int k = 0; k < 4; ++k) {
                const V3 a = v.get(be16(r + 24 * i + 16 + 2 * k));
                h = (h ^ std::uint32_t(a.x)) * 16777619u, h = (h ^ std::uint32_t(a.y)) * 16777619u, h = (h ^ std::uint32_t(a.z)) * 16777619u;
            }
        return h;
    }
#endif
    void* take(std::size_t bytes) {
        void* const p = pool + used;
        used += (bytes + 15u) & ~std::size_t(15);
        return p;
    }
    void empty() { used = 0, models = pieces = 0, ++era; }
    // Null: it cannot be kept (more than there is room for).
    const Model* get(std::uint32_t records, std::uint32_t vertices, std::int32_t count, const std::uint8_t* recs, const FastVerts& verts) {
        std::uint32_t h = (records ^ vertices * 0x9e3779b1u ^ std::uint32_t(count) << 20) * 0x85ebca6bu >> 21;
        for (;; h = (h + 1) & (kSlots - 1)) {
            Model& m = slot[h];
            if (m.era != era) break;
            if (m.records == records && m.vertices == vertices && m.count == count) {
#ifdef SPE_MODEL_CHECK
                if (m.sum != sum_of(recs, verts, count)) std::fprintf(stderr, "model %08x %08x %d changed\n", records, vertices, int(count)), std::abort();
#endif
                return &m;
            }
        }
        // The most it can take: a corner for each of its polygons', the paddings.
        const std::size_t most = std::size_t(count) * (4 * 16 + 16 + sizeof(ModelPolygon)) + 128u * (std::size_t(count) / 15 + 1);
        if (most > kPool / 4) return nullptr;
        if (used + most > kPool || models >= kSlots * 3 / 4 || pieces + count / 15 + 2 > kPieces) return models_now(), empty(), get(records, vertices, count, recs, verts);
        Model& m = slot[h];
        m.records = records, m.vertices = vertices, m.count = count, m.era = era, m.piece = std::uint16_t(pieces), m.pieces = 0;
        ++models;
#ifdef SPE_MODEL_CHECK
        m.sum = sum_of(recs, verts, count);
#endif
        for (std::int32_t at = count - 1; at >= 0;) {
            static std::int32_t index[64];
            static ModelPolygon poly[64];
            int nv = 0, n = 0;
            const std::int32_t first = at;
            for (; at >= 0 && n < 60; --at, ++n) {
                const std::uint8_t* const r = recs + 24 * at;
                ModelPolygon& q = poly[n];
                const int before = nv;
                for (std::uint32_t k = 0; k < 4; ++k) {
                    const std::int32_t i = be16(r + 16 + 2 * k);
                    int j = 0;
                    while (j < nv && index[j] != i) ++j;
                    if (j == nv) index[nv++] = i;
                    q.v[k] = std::uint8_t(j);
                }
                if (nv > 60) { nv = before; break; }
                q.mode = be16(r + 12), q.word = be16(r + 14);
            }
            ModelPiece& c = piece[pieces++];
            ++m.pieces;
            auto* const corner = static_cast<float (*)[4]>(take(16u * std::size_t((nv + 3) & ~3)));
            auto* const normal = static_cast<vec::Normal*>(take(16u * std::size_t((n + 3) & ~3)));
            auto* const polys = static_cast<ModelPolygon*>(take(sizeof(ModelPolygon) * std::size_t(n)));
            constexpr float k = 1.0f / 65536.0f;
            for (int j = 0; j < ((nv + 3) & ~3); ++j) {
                const V3 v = verts.get(index[j < nv ? j : 0]);
                corner[j][0] = float(v.x) * k, corner[j][1] = float(v.y) * k, corner[j][2] = float(v.z) * k, corner[j][3] = 1;
            }
            for (int j = 0; j < ((n + 3) & ~3); ++j) {
                const std::uint8_t* const r = recs + 24 * (first - (j < n ? j : 0));
                normal[j] = {float(be32(r)) * k, float(be32(r + 4)) * k, float(be32(r + 8)) * k, 32 * poly[j < n ? j : 0].v[0]};
            }
            std::memcpy(polys, poly, sizeof(ModelPolygon) * std::size_t(n));
            c = {corner, normal, polys, std::uint16_t(nv), std::uint16_t(n), first};
        }
        return &m;
    }
};
Models g_models;
vec::Work g_work;

inline void model_out(gfx::Poly& p, const vec::Corner& a, const vec::Corner& b, const vec::Corner& c, const vec::Corner& e, std::uint32_t fade,
                      std::uint16_t word, std::uint16_t mode, std::uint8_t flag) {
    p.xy[0] = std::int16_t(a.x), p.xy[1] = std::int16_t(a.y), p.xy[2] = std::int16_t(b.x), p.xy[3] = std::int16_t(b.y);
    p.xy[4] = std::int16_t(c.x), p.xy[5] = std::int16_t(c.y), p.xy[6] = std::int16_t(e.x), p.xy[7] = std::int16_t(e.y);
    p.fade = fade, p.tex = poly_texture(word, flag), p.mode = std::uint8_t((mode >> 4) & 0xf);
}

// A model to be drawn: what its writer was called with. The course's walk calls a writer for each of its models, one here and
// one there; the walk and the writer together are more code than the PSP's instruction cache holds, so the calls are only
// noted, and all of them drawn in one go, before anything else is written or read by the same counters (models_now).
struct ModelCall {
    Mat m;
    const Model* model;
    const ClipWriter* clip;    // null for the cached writers' (what needs clipping is dropped)
    const std::uint8_t* recs;
    FastVerts verts;
    std::uint32_t counter, key_table;
    std::int32_t near, lift_at;
    std::uint8_t flag;
    bool right_literal, skip97, key_lift, fades;
    std::uint8_t kind;           // 0 a cached writer's, 1 a clipping one's, 2 the cars' projector's
    std::uint32_t add[2];        // to the greatest depth, for a key by modes 3 and 4
};
constexpr int kCalls = 192;
ModelCall g_call[kCalls];
int g_calls = 0;
std::uint32_t g_called = 0;  // the polygons in them

// The writers' keys by mode (mode_key; the cars' projector adds more in modes 3 and 4).
inline std::uint32_t model_key(const ModelCall& w, unsigned mode, std::int32_t a, std::int32_t b, std::int32_t c, std::int32_t e) {
    if (mode == 0) return (std::uint32_t(a) + std::uint32_t(b) + std::uint32_t(c) + std::uint32_t(e)) >> 2;
    if (mode == 1) return std::uint32_t(std::min(std::min(a, b), std::min(c, e)));
    if (mode > 4) unported(w.key_table + 4 * mode);
    const std::uint32_t most = std::uint32_t(std::max(std::max(a, b), std::max(c, e)));
    return mode == 2 ? most : most + w.add[mode - 3];
}

template <class Writer>
std::uint32_t call_model(const Writer& w, const Model& model, const ClipWriter* clip, bool right_literal, const std::uint8_t* recs, const FastVerts& verts,
                         std::uint8_t flag) {
    ModelCall& c = g_call[g_calls++];
    c.m = load_mat(matrix(w.matrix_ptr)), c.model = &model, c.clip = clip, c.recs = recs, c.verts = verts;
    c.kind = clip ? 1 : 0, c.fades = true, c.add[0] = 0x00010000u, c.add[1] = 0x000b8000u;
    c.counter = w.counter, c.key_table = w.key_table, c.near = G<int>(0x06063f08).get(), c.lift_at = w.key_lift ? G<int>(0x06063f54).get() : 0;
    c.flag = flag, c.right_literal = right_literal, c.key_lift = w.key_lift, c.skip97 = w.skip_0x97 && G<short>(0x0605be36).get() != 0;
    g_called += std::uint32_t(model.count);
    // (The walk stops short of 1600 by the counter: it must be up to date well before.)
    const std::uint32_t counter = G<uint>(w.counter).get();
    if (g_calls == kCalls || counter + g_called > 1344) models_now();
    return G<uint>(w.counter).get();
}

void run_model(const ModelCall& w) {
    static vec::Points points[3];
    const ClipWriter* const clip = w.clip;
    const std::uint8_t* const recs = w.recs;
    const FastVerts verts = w.verts;
    const Mat& m = w.m;
    const std::int32_t near = w.near, lift_at = w.lift_at;
    const bool skip97 = w.skip97, right_literal = w.right_literal;
    const std::uint8_t flag = w.flag;
    const Model& model = *w.model;
    vec::Points& p = points[w.kind];
    p.set(near, clip ? 300 : 200);
    p.set_rows(m.k);
    const std::int32_t near_end = w.fades && g_far_limit ? g_far_limit - (31 << 16) : 0x7fffffff;
    std::uint32_t counter = G<uint>(w.counter).get();
    vec::Work& s = g_work;
    for (const ModelPiece *c = &g_models.piece[model.piece], *end = c + model.pieces; c < end; ++c) {
        vec::mesh(c->corner, c->corners, c->normal, c->polygons, s, p);
        const ModelPolygon* q = c->poly;
        for (int i = 0; i < c->polygons; ++i, ++q) {
            if (!(s.front[i] > 0) && (q->mode & 8) == 0) continue;
            const vec::Corner &a = s.corner[q->v[0]], &b = s.corner[q->v[1]], &g = s.corner[q->v[2]], &e = s.corner[q->v[3]];
            const std::int32_t any = a.code | b.code | g.code | e.code, all = a.code & b.code & g.code & e.code;
            if (any & (vec::kNear | vec::kRange)) {
                if (!clip || (all & vec::kNear) || (skip97 && q->word == 0x97)) continue;
                const std::uint8_t* const rec = recs + 24 * (c->last - i);
                std::int32_t xy[8], d[4];
                if (!clipped_one(*clip, m, near, verts, rec, q->mode, xy, d)) continue;
                const std::uint32_t fade = g_far_limit ? fade_of(d) : 0;
                if (fade == kFadeGone) continue;
                std::uint32_t key = mode_key(w.key_table, q->mode & 7u, d);
                if (w.key_lift && lift_at > std::int32_t(std::uint32_t(verts.get(std::int32_t(be16(rec + 20))).y) + 0x20000u)) key += 0x000a0000u;
                fast_emit(w.counter, counter, 0, rec, q->mode, xy, flag, key, fade);
                ++counter;
                continue;
            }
            if (all) {
                if (all & (vec::kLeft | vec::kTop | vec::kBottom)) continue;
                if (!right_literal) continue;
            }
            if (right_literal && (a.code & b.code & g.code & ~e.code & vec::kRight)) continue;
            if (skip97 && q->word == 0x97) continue;
            std::uint32_t fade = 0;
            if (a.z > near_end || b.z > near_end || g.z > near_end || e.z > near_end) {
                const std::int32_t d[4] = {a.z, b.z, g.z, e.z};
                if ((fade = fade_of(d)) == kFadeGone) continue;
            }
            std::uint32_t key = model_key(w, q->mode & 7u, a.z, b.z, g.z, e.z);
            if (w.key_lift) {
                const std::int32_t y = clip ? verts.get(std::int32_t(be16(recs + 24 * (c->last - i) + 20))).y : std::int32_t(a.cam[1] * 65536.0f);
                if (lift_at > std::int32_t(std::uint32_t(y) + 0x20000u)) key += 0x000a0000u;
            }
            model_out(*poly_slot(counter), a, b, g, e, fade, q->word, q->mode, flag);
            poly_key(counter, key);
            ++counter;
        }
    }
    G<uint>(w.counter) = counter;
}
const Model* model_of(std::uint32_t records, std::uint32_t vertices, std::int32_t count, const std::uint8_t* recs, const FastVerts& verts) {
    return g_direct && g_keep_models ? g_models.get(records, vertices, count, recs, verts) : nullptr;
}
// Records and vertices in plain memory, aligned, with no widescreen or modern capture: the fast walks apply.
bool fast_ok(std::uint32_t records, std::uint32_t vertices, std::int32_t count, bool shorts, const std::uint8_t*& r,
             FastVerts& v) {
    if (count <= 0 || (records & 3u) || (vertices & (shorts ? 1u : 3u)) || wide::modern() || wide::margin() != 0)
        return false;
    r = plain(records, 24u * std::uint32_t(count));
    v = {plain(vertices, shorts ? 6u : 12u), shorts};
    return r && v.base;
}
#endif

}  // namespace

// The walk shared by the cached writers: the cache is emptied (64 tags set to -1), then the records from the last down.
// The output record's address uses the counter's low 16 bits (mulu.w).
std::uint32_t run_cached(const CachedWriter& w, std::uint32_t records, std::uint32_t vertices, std::uint8_t flag,
                         std::int32_t count) {
    if (g_skip) return G<uint>(w.counter).get();
#if SPE_GAME_FAST_WH
    const std::uint8_t* fr;
    FastVerts fv;
    if (fast_ok(records, vertices, count, w.short_vertices, fr, fv)) {
        if (!vec::ready()) return run_cached_fast(w, fr, fv, flag, count);
        if (const Model* const m = model_of(records, vertices, count, fr, fv)) return call_model(w, *m, nullptr, w.right_clip_literal, fr, fv, flag);
        models_now();
        return run_cached_vec(w, fr, fv, flag, count);
    }
    models_now();
#endif
    for (std::uint32_t i = 0; i < 64; ++i) G<int>(w.cache + 16 * i) = -1;
    const std::int32_t near = G<int>(0x06063f08).get();
    const Mat m = load_mat(matrix(w.matrix_ptr));  // (the matrix stack pointer and matrix do not change in a walk)
    const bool modern = wide::modern(), wide_sides = wide::margin() != 0;  // (set between frames, never in a walk)
    std::array<V3, 64>* mirror = modern ? &camera_mirror(w.cache) : nullptr;
    std::uint32_t rec = records + 24u * std::uint32_t(count);
    std::uint32_t left = std::uint32_t(count);  // dt r7
    wide::Corners cn;
    cn.near_depth = near;
    do {
        rec -= 24;
        std::int32_t xy[8], d[4];
        bool screen_drop = false;
        const bool kept = cached_record(w, m, modern, mirror, rec, vertices, near, xy, d, screen_drop, cn);
        if (kept || (screen_drop && wide_sides)) {
            const bool lift =
                w.key_lift && G<int>(0x06063f54).get() > std::int32_t(G<uint>(w.y0_store).get() + 0x20000u);
            if (!kept) {
                side(w.counter, rec, xy, flag, w.key_table, d, lift, cn);
                continue;
            }
            if (modern) kept_corners(w.counter, cn);
            const std::uint32_t counter = G<uint>(w.counter).get();
            const std::uint32_t out = 0x0608ac20u + 24u * (counter & 0xffffu);
            std::uint32_t key = mode_key(w.key_table, G<ushort>(rec + 12).get() & 7u, d);
            if (lift) key += 0x000a0000u;
            emit(w.counter, out, rec, xy, flag, key);
        }
    } while (--left != 0);
    return G<uint>(w.counter).get();
}

// The walk shared by the clipping writers (no cache).
std::uint32_t run_clipped(const ClipWriter& w, std::uint32_t records, std::uint32_t vertices, std::uint8_t flag,
                          std::int32_t count) {
    if (g_skip) return G<uint>(w.counter).get();
#if SPE_GAME_FAST_WH
    const std::uint8_t* fr;
    FastVerts fv;
    if (fast_ok(records, vertices, count, w.short_vertices, fr, fv)) {
        if (!vec::ready()) return run_clipped_fast(w, fr, fv, flag, count);
        if (const Model* const m = model_of(records, vertices, count, fr, fv)) return call_model(w, *m, &w, false, fr, fv, flag);
        models_now();
        return run_clipped_vec(w, fr, fv, flag, count);
    }
    models_now();
#endif
    const std::int32_t near = G<int>(0x06063f08).get();
    const Mat m = load_mat(matrix(w.matrix_ptr));
    const bool wide_sides = wide::margin() != 0;
    std::uint32_t rec = records + 24u * std::uint32_t(count);
    std::uint32_t left = std::uint32_t(count);
    do {
        rec -= 24;
        std::int32_t xy[8];
        std::uint32_t out = 0;
        bool screen_drop = false;
        wide::Corners cn;
        const bool kept = clipped_record(w, m, rec, vertices, near, xy, out, screen_drop, cn);
        if (kept || (screen_drop && wide_sides)) {
            const std::int32_t d[4] = {G<int>(w.camera + 8).get(), G<int>(w.camera + 20).get(),
                                       G<int>(w.camera + 32).get(), G<int>(w.camera + 44).get()};
            const bool lift =
                w.key_lift && G<int>(0x06063f54).get() > std::int32_t(G<uint>(w.y2_store).get() + 0x20000u);
            if (!kept) {
                side(w.counter, rec, xy, flag, w.key_table, d, lift, cn);
                continue;
            }
            kept_corners(w.counter, cn);
            std::uint32_t key = mode_key(w.key_table, G<ushort>(rec + 12).get() & 7u, d);
            if (lift) key += 0x000a0000u;
            emit(w.counter, out, rec, xy, flag, key);
        }
    } while (--left != 0);
    return G<uint>(w.counter).get();
}

void models_now() {
#if SPE_GAME_FAST_WH
    const int n = g_calls;
    g_calls = 0, g_called = 0;
    for (int i = 0; i < n; ++i) run_model(g_call[i]);
#endif
}
bool call_car(const Side& s, std::uint32_t counter, std::uint32_t key_table, std::uint32_t records, int count, std::uint8_t flag) {
#if SPE_GAME_FAST_WH
    if (wide::modern() || wide::margin() != 0) return false;
    const std::uint8_t* const recs = plain(records, 24u * std::uint32_t(count));
    const FastVerts verts{plain(s.in, 12u * std::uint32_t(s.count)), false};
    if (!recs || !verts.base) return false;
    const Model* const model = g_models.get(records, s.in, count, recs, verts);
    if (!model) return false;
    ModelCall& c = g_call[g_calls++];
    c.m = load_mat(s.matrix), c.model = model, c.clip = nullptr, c.recs = recs, c.verts = verts;
    c.counter = counter, c.key_table = key_table, c.near = 0, c.lift_at = 0, c.flag = flag;
    c.right_literal = true, c.skip97 = c.key_lift = c.fades = false;
    c.kind = 2, c.add[0] = 0x00200000u, c.add[1] = 0x00400000u;
    g_called += std::uint32_t(count);
    const_cast<Side&>(s).count = 0;
    if (g_calls == kCalls) models_now();
    return true;
#else
    (void)s, (void)counter, (void)key_table, (void)records, (void)count, (void)flag;
    return false;
#endif
}
void forget_models() {
#if SPE_GAME_FAST_WH
    g_calls = 0, g_called = 0;
    g_models.empty();
#endif
}

}  // namespace poly

// 0x0602a214 (r4 = the records, r5 = the 12-byte vertex table, r6 = the flag, r7 = the count): the clipping writer for
// the cell window's rim (camera space at 0x0608a7a0, near flags 0x0608a798, normal 0x0608a7d0, screen 0x0608a800, range
// flags 0x0608a790; key table 0x0602a820). Drops the 0x97 records while 0x0605be36 is set. The SH-2 leaves in r0 the
// new counter after an emitted last record and a leftover value after a dropped one; the port returns the counter
// (the walks pass it up to the slave job 0x0600c170, whose result nothing reads). The same holds for the other three.
uint f_0602a214(int param_1, int param_2, ushort param_3, int param_4) {
    static constexpr poly::ClipWriter w{0x0608a7a0, 0x0608a798, 0x0608a7d0, 0x0608a800, 0x0608a790, 0x0602a820,
                                        0,          0,          false,      true,       false};
    return poly::run_clipped(w, std::uint32_t(param_1), std::uint32_t(param_2), std::uint8_t(param_3), param_4);
}

// 0x0602a834: the master's copy of 0x0602abb8 (the cell walk 0x06006868's second lists): the master's matrix stack
// 0x06089edc and counter 0x060620d0; cache 0x0608a820, screen 0x0602ab68, depths 0x0602ab88, normal 0x0602ab98, key
// table 0x0602aba4. Its leaves 0x0602aaa0, 0x0602ab00 and 0x0602ab3a are helpers.
uint f_0602a834(int param_1, undefined4 param_2, ushort param_3, int param_4) {
    static constexpr poly::CachedWriter w{0x0608a820, 0x0602ab68, 0x0602ab88, 0x0602ab98, 0x0602aba4, 0,
                                          0,          false,      true,       false,      true,       0x06089edc,
                                          0x060620d0};
    return poly::run_cached(w, std::uint32_t(param_1), param_2, std::uint8_t(param_3), param_4);
}

// 0x0602af3c: the master's copy of 0x0602b9e0 (course 2's second lists): matrix stack 0x06089edc, counter 0x060620d0;
// cache 0x06094620, screen 0x0602b2c8, depths 0x0602b2e8, normal 0x0602b2f8, widened vertex 0x0602b304, the first
// vertex's camera y 0x0602b310, key table 0x0602b314. Its leaves 0x0602b1d6, 0x0602b258 and 0x0602b298 are helpers.
uint f_0602af3c(int param_1, undefined4 param_2, ushort param_3, int param_4) {
    static constexpr poly::CachedWriter w{0x06094620, 0x0602b2c8, 0x0602b2e8, 0x0602b2f8, 0x0602b314, 0x0602b304,
                                          0x0602b310, true,       false,      true,       true,       0x06089edc,
                                          0x060620d0};
    return poly::run_cached(w, std::uint32_t(param_1), param_2, std::uint8_t(param_3), param_4);
}

// 0x0602abb8 (r4 = the records, r5 = the 12-byte vertex table, r6 = the flag, r7 = the count): the cached writer (cache
// 0x06094220; screen 0x0602aeec, depths 0x0602af0c, normal 0x0602af1c, key table 0x0602af28, all in the program's own
// page). Its leaves 0x0602ae24 (transform), 0x0602ae84 (projection) and 0x0602aebe (cache probe) branch straight to the
// record's reject or past the vertex, so they are helpers here. Drops the 0x97 records while 0x0605be36 is set.
uint f_0602abb8(int param_1, undefined4 param_2, ushort param_3, int param_4) {
    static constexpr poly::CachedWriter w{0x06094220, 0x0602aeec, 0x0602af0c, 0x0602af1c, 0x0602af28, 0,
                                          0,          false,      true,       false,      true};
    return poly::run_cached(w, std::uint32_t(param_1), param_2, std::uint8_t(param_3), param_4);
}

}  // namespace spe::game
