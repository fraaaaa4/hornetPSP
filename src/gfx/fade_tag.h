// The PSP's distance fade, carried by the VDP1 command itself: four 5-bit opacities (corners A B C D, 31 opaque) in the
// words the VDP1 does not read (CMDLINK without a jump, CMDGRDA without gouraud, the word after it). A 28-bit hash of
// the command's own words tells a tag from what an earlier list left in the slot. The tag travels with the list,
// whatever copies it.
#pragma once

#include <cstdint>
#include <cstring>

namespace spe::gfx {

inline constexpr std::uint32_t kFadeValid = 1u << 20;  // (over the four opacities: a fade, not "none")

// Of the command's bytes 6..0x1b: colour, texture, size and corners.
inline std::uint32_t fade_hash(const std::uint8_t* cmd) {
    std::uint32_t h = 2166136261u;
    for (int i = 6; i < 0x1c; i += 2) {
        std::uint16_t w;
        std::memcpy(&w, __builtin_assume_aligned(cmd + i, 2), 2);
        h = (h ^ w) * 16777619u;
    }
    return (h ^ (h >> 28)) & 0x0fffffffu;
}
// No jump, no skip, no gouraud: the three words are free.
inline bool fade_room(const std::uint8_t* cmd) { return (cmd[0] & 0xf0) == 0 && (cmd[5] & 7) != 4; }

inline void fade_put(std::uint8_t* cmd, std::uint32_t fade) {
    if (!fade_room(cmd)) return;
    const std::uint32_t h = fade ? fade_hash(cmd) : 0;
    const std::uint16_t link = std::uint16_t(h >> 12);
    const std::uint32_t tail = fade ? (fade & 0xfffffu) << 12 | (h & 0xfffu) : 0;
    std::memcpy(cmd + 2, &link, 2);
    if (fade) std::memcpy(cmd + 0x1c, &tail, 4);
}
// The four opacities | kFadeValid, or 0.
inline std::uint32_t fade_get(const std::uint8_t* cmd) {
    std::uint16_t link;
    std::memcpy(&link, cmd + 2, 2);
    if (link == 0 || !fade_room(cmd)) return 0;
    std::uint32_t tail;
    std::memcpy(&tail, cmd + 0x1c, 4);
    const std::uint32_t h = fade_hash(cmd);
    if (link != std::uint16_t(h >> 12) || (tail & 0xfffu) != (h & 0xfffu)) return 0;
    return tail >> 12 | kFadeValid;
}

}  // namespace spe::gfx
