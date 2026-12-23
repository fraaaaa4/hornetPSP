// The logic rate's cube-root factors (D0007, rate.h): computed at run time from the game's constants as they are
// first used, never tabled in the repository.
#include "game/rate.h"

#include <cmath>
#include <cstring>
#include <unordered_map>

#include "game/functions.h"

namespace spe::game {
#if SPE_GAME_FAST_WH
std::uint32_t slow_load(std::uint32_t a, int size) {
    // Work RAM low: the course's and the models' tables, most of what comes here.
    if ((a & (0xDFF00000u | std::uint32_t(size - 1))) == 0x00200000u) {
        const std::uint8_t* const p = sat::g_wl_base + (a & 0xFFFFFu);
        if (size == 4) {
            std::uint32_t v;
            std::memcpy(&v, __builtin_assume_aligned(p, 4), 4);
            return __builtin_bswap32(v);
        }
        if (size == 2) {
            std::uint16_t v;
            std::memcpy(&v, __builtin_assume_aligned(p, 2), 2);
            return __builtin_bswap16(v);
        }
        return p[0];
    }
    return size == 1 ? mem().r8(a) : size == 2 ? mem().r16(a) : mem().r32(a);
}
void slow_store(std::uint32_t a, std::uint32_t v, int size) {
    if (size == 1) mem().w8(a, std::uint8_t(v));
    else if (size == 2) mem().w16(a, std::uint16_t(v));
    else mem().w32(a, v);
}
bool copy_to_vdp2(std::uint32_t dst, std::uint32_t src, std::uint32_t n) {
    sat::Memory& m = mem();
    const std::uint32_t at = dst & 0x7ffffu;
    if ((src & 1u) || at + n > 0x80000u || (src & 0x0fffffffu) >= 0x06100000u ||
        ((src & 0x0ff00000u) != 0x06000000u && (src & 0x0ff00000u) != 0x00200000u))
        return false;
    const std::uint8_t* const s = m.host(src, n);
    if (!s) return false;
    std::uint8_t* const d = m.vdp2_vram.data() + at;
    for (std::uint32_t i = 0; i + 1 < n; i += 2) {
        std::uint16_t x, y;
        std::memcpy(&x, __builtin_assume_aligned(s + i, 2), 2), std::memcpy(&y, __builtin_assume_aligned(d + i, 2), 2);
        if (x != y) std::memcpy(__builtin_assume_aligned(d + i, 2), &x, 2), m.vdp2_dirty[(at + i) >> 10] = 1;
    }
    return true;
}
#endif
}  // namespace spe::game

namespace spe::game::rate {

namespace {
// round(x * 2^32) for 0 <= x < 8 (std::cbrt is correctly rounded on the toolchain's library for these inputs; the
// result is cached, so one run sees one value per constant).
std::uint64_t q32(double x) { return std::uint64_t(std::llround(x * 4294967296.0)); }
std::uint64_t root_q32_slow(std::int32_t k) {
    static std::unordered_map<std::int32_t, std::uint64_t> cache;
    const auto it = cache.find(k);
    if (it != cache.end()) return it->second;
    return cache[k] = k <= 0 ? 0 : q32(std::cbrt(double(k) / 65536.0));
}
std::uint64_t ease_q32_slow(std::int32_t k) {
    static std::unordered_map<std::int32_t, std::uint64_t> cache;
    const auto it = cache.find(k);
    if (it != cache.end()) return it->second;
    const double keep = k >= 0x10000 ? 0.0 : 1.0 - double(k) / 65536.0;
    return cache[k] = k <= 0 ? 0 : q32(1.0 - std::cbrt(keep));
}
}  // namespace

std::uint64_t root_q32(std::int32_t k) {
    // At 60 this runs for every damped value of every object: a direct-mapped front, the map behind it.
    static std::int32_t key[64];
    static std::uint64_t val[64];  // (key 0 starts as its own answer: 0)
    const std::uint32_t h = (std::uint32_t(k) * 2654435761u) >> 26;
    if (key[h] == k) return val[h];
    return key[h] = k, val[h] = root_q32_slow(k);
}

std::uint64_t ease_q32(std::int32_t k) {
    // At 60 this runs for every damped value of every object: a direct-mapped front, the map behind it.
    static std::int32_t key[64];
    static std::uint64_t val[64];  // (key 0 starts as its own answer: 0)
    const std::uint32_t h = (std::uint32_t(k) * 2654435761u) >> 26;
    if (key[h] == k) return val[h];
    return key[h] = k, val[h] = ease_q32_slow(k);
}

}  // namespace spe::game::rate
