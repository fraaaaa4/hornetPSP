// The polygon writers of the slave draw job (0x0602abb8, 0x0602a214, 0x0602b9e0, 0x0602bdcc) and of the master's share
// (0x0602a834, 0x06029bf4, 0x0602af3c, 0x0602b328): eight copies of one pipeline that differ in their vertex format,
// their scratch buffers, the matrix stack and output counter they use, and a few tests. Each walks a list of 24-byte
// records from the last down: the record's normal at +0, +4, +8, the mode word at +12 (bits 0-2 the sort-key mode, bit
// 3 no back-face test, bits 4-7 the output's +4 byte), a word at +14, four vertex indexes at +16..+22. A record that
// survives becomes a 24-byte output record at 0x0608ac20 + 24 * the counter 0x060620d4, its sort key goes to
// 0x0606a4f8[counter], and the counter advances. The SH-2 code keeps its scratch in the image (some of it inside the
// program's own pages), so the port writes the same buffers in the same order.
#pragma once

#include <cstdint>

#include <cstring>

#include "game/port.h"
#include "gfx/poly_list.h"

namespace spe::game::poly {

// A picture the host leaves out (code_0600b.cpp, 0x0600bffc): the writers and transforms do nothing. They write only
// the frame's polygon records, their count and scratch; all the game's state is kept by their callers.
inline bool g_skip = false;

// The course's far limit (camera depth, 16.16; 0: none, the game's own picture), set by the host between pictures: the
// course's polygons turn transparent over the last 31 units before it and are left out past it (gfx/fade_tag.h).
inline std::int32_t g_far_limit = 0;
// By record slot (0x0608ac20): the four corners' opacities | kFadeValid, 0 opaque. Cleared at each frame's end.
inline std::uint32_t g_fade[2048] = {};
inline bool g_fade_used = false;
inline std::uint32_t g_fade_master = 0;  // the master's count before the lists are merged (0x060078dc)
inline constexpr std::uint32_t kFadeGone = ~0u;
inline std::uint32_t fade_of(const std::int32_t (&d)[4]) {
    const std::int32_t near_end = g_far_limit - (31 << 16);
    if (d[0] <= near_end && d[1] <= near_end && d[2] <= near_end && d[3] <= near_end) return 0;
    std::uint32_t f = 0;
    for (int k = 0; k < 4; ++k) {
        const std::int32_t a = (g_far_limit - d[k]) >> 16;
        f = f << 5 | std::uint32_t(a < 0 ? 0 : a > 31 ? 31 : a);
    }
    return f ? f | 1u << 20 : kFadeGone;
}
inline void fade_slot(std::uint32_t slot, std::uint32_t f) {
    if (f && slot < 2048) g_fade[slot] = f, g_fade_used = true;
}

// The PSP's: the writers' records go to the renderer as they are (gfx/poly_list.h), by the same counters and slots as the
// game's own (0x0608ac20: the master's from 0, the slave's from 600), and 0x060078dc sorts them there. Set by the host,
// between pictures.
inline bool g_direct = false;
inline bool g_keep_models = true;  // (with it: the course's models kept ready for the vector unit, code_0602a.cpp)
void models_now();                 // those whose drawing is only noted yet: before the counters or the list are used
void forget_models();              // a scene starts: other data may stand where theirs did
inline constexpr std::uint32_t kPolySlots = 1664;  // (the writers stop short of 1600)
inline gfx::Poly g_poly_store[2][kPolySlots];      // the picture being written, and the one on show
inline gfx::Poly* g_poly = g_poly_store[0];
inline std::uint16_t g_poly_key[kPolySlots];  // the picture's sort keys (0x0606a4f8)
inline gfx::Poly* poly_slot(std::uint32_t counter) { return &g_poly[counter < kPolySlots ? counter : kPolySlots - 1]; }
inline void poly_key(std::uint32_t counter, std::uint32_t key) {
    if (counter < kPolySlots) g_poly_key[counter] = std::uint16_t((0u - key) >> 12);
}
// `word`: the record's +14 word (9: a plain polygon); `flag`: the writer's flag byte.
inline std::uint16_t poly_texture(std::uint16_t word, std::uint8_t flag) {
    return word == 9 ? gfx::kFlat : std::uint16_t(std::int32_t(std::int16_t(word)) + (std::int32_t(flag) << 6));
}

// Plain memory by host pointer, big-endian longwords and halfwords in place.
inline const std::uint8_t* plain(std::uint32_t a, std::uint32_t len) { return mem().host(a, len); }
inline std::int32_t be32(const std::uint8_t* p) {
    std::uint32_t v;
    std::memcpy(&v, __builtin_assume_aligned(p, 4), 4);
    return std::int32_t(__builtin_bswap32(v));
}
inline std::uint16_t be16(const std::uint8_t* p) {
    std::uint16_t v;
    std::memcpy(&v, __builtin_assume_aligned(p, 2), 2);
    return __builtin_bswap16(v);
}
inline void put32(std::uint8_t* p, std::int32_t v) {
    const std::uint32_t x = __builtin_bswap32(std::uint32_t(v));
    std::memcpy(__builtin_assume_aligned(p, 4), &x, 4);
}
inline void put16(std::uint8_t* p, std::uint16_t v) {
    const std::uint16_t x = __builtin_bswap16(v);
    std::memcpy(__builtin_assume_aligned(p, 2), &x, 2);
}

// A writer with the 64-entry transformed-vertex cache (16 bytes per entry: index or -1, projected x, y, depth), no
// near-plane clipping: a vertex at or behind the near depth 0x06063f08 drops the record.
struct CachedWriter {
    std::uint32_t cache;          // the 64 entries
    std::uint32_t screen;         // 4 x (x, y) projected
    std::uint32_t depth;          // 4 depths (the first vertex's camera x, y, z first)
    std::uint32_t normal;         // the rotated normal
    std::uint32_t key_table;      // the sort-key jump table (modes 0-4 are code)
    std::uint32_t scratch;        // short vertices: the widened vertex (0 for 12-byte vertices)
    std::uint32_t y0_store;       // where the first vertex's camera y is kept (0: not kept)
    bool short_vertices;          // 6-byte vertices (three shorts << 11) instead of 12-byte ones
    bool skip_0x97;               // drop records whose +14 word is 0x97 while the word 0x0605be36 is set
    bool key_lift;                // add 0xa0000 to the key while 0x06063f54 > the kept y + 0x20000
    bool right_clip_literal;      // the right screen edge test as the listing has it (see code_0602a.cpp)
    std::uint32_t matrix_ptr = 0x0608a52c;  // the matrix stack pointer: the slave's; the master's is 0x06089edc
    std::uint32_t counter = 0x060620d4;     // the output counter: the slave's; the master's is 0x060620d0
};

// A writer that clips: near flags per vertex, the near clippers 0x060276cc / 0x060279b0 / 0x06029740 by the count of
// vertices behind the near depth, projection, range flags, the screen clippers 0x06007e08 / 0x06022820 / 0x06022ae0 by
// the count of points out of range.
struct ClipWriter {
    std::uint32_t camera;         // 4 x (x, y, z) camera space
    std::uint32_t near_flags;     // 4 words
    std::uint32_t normal;         // the rotated normal
    std::uint32_t screen;         // 4 x (x, y) projected
    std::uint32_t range_flags;    // 4 words
    std::uint32_t key_table;      // the sort-key jump table
    std::uint32_t scratch;        // short vertices: the widened vertex (0 for 12-byte vertices)
    std::uint32_t y2_store;       // short vertices: the third vertex's widened y is kept here (0: not kept)
    bool short_vertices;
    bool skip_0x97;
    bool key_lift;                // as CachedWriter, against the y kept at y2_store
    std::uint32_t matrix_ptr = 0x0608a52c;
    std::uint32_t counter = 0x060620d4;
};

// The transformed corners of the slave (0x060961a8) and the master (0x06094fa8) with the vector unit: kept here, not in
// the image, until the next transform there. n 0: they are in the image.
struct Side {
    static constexpr int kMax = 508;
    int n = 0;
    std::uint32_t matrix = 0, in = 0;  // not transformed yet: what with, which, how many (its projector most often
    int count = 0;                     // draws them from a kept model: call_car); count 0: nothing waits
    alignas(16) std::int32_t cam[kMax + 4][4];
    alignas(16) std::int32_t scr[kMax + 4][4];
};
extern Side g_side[2];
// The corners that wait, transformed after all.
void side_now(Side& s);
// The projector's call (0x06031df4, 0x06031a28) as a kept model's, noted for models_now. False: it cannot be.
bool call_car(const Side& s, std::uint32_t counter, std::uint32_t key_table, std::uint32_t records, int count, std::uint8_t flag);
inline Side* side_of(std::uint32_t out) {
    return out == 0x060961a8 ? &g_side[0] : out == 0x06094fa8 ? &g_side[1] : nullptr;
}
// Puts them into the image after all, for a walk that reads them there.
inline void side_out(std::uint32_t out) {
    Side* const s = side_of(out);
    if (!s || !s->n) return;
    for (int i = 0; i < s->n; ++i)
        for (std::uint32_t k = 0; k < 3; ++k) G<int>(out + 12 * std::uint32_t(i) + 4 * k) = s->cam[i][k];
    s->n = 0;
}

// The vertex transform of 0x06032158 (slave) and 0x06031d8c (master): `count` 12-byte vertices from `in` through the
// matrix at `m` (rows, then translation at +0x24) into `out`.
void transform_vertices(std::uint32_t m, std::uint32_t in, std::uint32_t out, int count);

std::uint32_t run_cached(const CachedWriter& w, std::uint32_t records, std::uint32_t vertices, std::uint8_t flag,
                         std::int32_t count);
std::uint32_t run_clipped(const ClipWriter& w, std::uint32_t records, std::uint32_t vertices, std::uint8_t flag,
                          std::int32_t count);

}  // namespace spe::game::poly
