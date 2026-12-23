// Byte-exact images of the Saturn memories the game uses, addressed by Saturn address (docs/decisions/0001).
// Values are big-endian in the images, as on the Saturn, so a dump compares directly with the oracle's domains.
// I/O register ranges are Devices: plain register files by default, with behaviour where the game needs it.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <cstring>

// Little-endian hosts (x86, the PSP's MIPS): a big-endian access is one unaligned load/store plus a byte swap.
#if defined(__GNUC__) && defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define SPE_LE_FAST 1
#else
#define SPE_LE_FAST 0
#endif

#ifdef __PSP__
#define SPE_TRAP_CHECK(cond, a, n) \
    ((void)0)  // PSP: the debug write trap is never armed; skip its two loads and compare on every store
#else
#define SPE_TRAP_CHECK(cond, a, n) do { if (cond) on_trap(a, n); } while (0)
#endif

namespace spe::sat {
class Memory;
extern std::uint8_t*
    g_wh_base;  // WRAM-H image (set by the Memory constructor): the game's accessors reach 0x06xxxxxx with no call
extern std::uint8_t* g_wl_base;  // WRAM-L (0x002xxxxx), the same
extern Memory* g_mem_instance;   // the one Memory (set by its constructor): game code reaches it without a
                                 // function-local static's guard

// Sizes and bases (physical addresses: bits 27..0; the cache-through mirrors 0x2xxxxxxx map to the same place).
inline constexpr std::uint32_t kWramHBase = 0x06000000, kWramHSize = 0x100000;
inline constexpr std::uint32_t kWramLBase = 0x00200000, kWramLSize = 0x100000;
inline constexpr std::uint32_t kVdp1VramBase = 0x05C00000, kVdp1VramSize = 0x80000;
inline constexpr std::uint32_t kVdp1FbBase = 0x05C80000, kVdp1FbSize = 0x40000;
inline constexpr std::uint32_t kVdp2VramBase = 0x05E00000, kVdp2VramSize = 0x80000;
inline constexpr std::uint32_t kVdp2CramBase = 0x05F00000, kVdp2CramSize = 0x1000;
inline constexpr std::uint32_t kSoundRamBase = 0x05A00000, kSoundRamSize = 0x80000;
inline constexpr std::uint32_t kBackupBase = 0x00180000, kBackupSize = 0x10000;
// The port's own stack for locals the game addresses (src/game/port.h SatStack): an address the Saturn leaves
// unused (inside the WRAM-H mirror range, which the game never addresses), so it is in no compared image.
inline constexpr std::uint32_t kPortStackBase = 0x07F00000, kPortStackSize = 0x40000;

// A memory-mapped I/O range. Offsets are from the range's base; size is 1, 2 or 4; values are as the CPU sees
// them (big-endian assembly is the device's business).
class Device {
public:
    explicit Device(std::string name, std::uint32_t size) : name_(std::move(name)), regs_(size) {}
    virtual ~Device() = default;
    virtual std::uint32_t read(std::uint32_t offset, int size);
    virtual void write(std::uint32_t offset, int size, std::uint32_t value);
    const std::string& name() const { return name_; }
    std::vector<std::uint8_t>& regs() { return regs_; }
    std::uint32_t reg(std::uint32_t offset, int size) const;  // big-endian read of the register file
    void set_reg(std::uint32_t offset, int size, std::uint32_t value);

private:
    std::string name_;
    std::vector<std::uint8_t> regs_;
};

struct MemoryFault {
    std::uint32_t address;
    int size;
    bool write;
};

class Memory {
public:
    Memory();
    Memory(const Memory&) = delete;  // (its mappings and pages point into its own images)
    Memory& operator=(const Memory&) = delete;

    // Big-endian accesses (Stratos's performance survey, 2026-12-13). Plain memory (work RAM, VRAM, sound RAM...:
    // nearly every access the game makes) is reached inline through a page table; devices and the rest through the
    // mapping list (the same bytes either way). A write checks the debug trap first, as before.
    std::uint8_t r8(std::uint32_t a) {
        if (const std::uint8_t* h = paged(a, 1)) return h[0];
        return r8_mapped(a);
    }
    std::uint16_t r16(std::uint32_t a) {
        if (const std::uint8_t* h = paged(a, 2)) {
#if SPE_LE_FAST
            std::uint16_t v;
            std::memcpy(&v, h, 2);
            return __builtin_bswap16(v);
#else
            return std::uint16_t((h[0] << 8) | h[1]);
#endif
        }
        return r16_mapped(a);
    }
    std::uint32_t r32(std::uint32_t a) {
        if (const std::uint8_t* h = paged(a, 4)) {
#if SPE_LE_FAST
            std::uint32_t v;
            std::memcpy(&v, h, 4);
            return __builtin_bswap32(v);
#else
            return (std::uint32_t(h[0]) << 24) | (std::uint32_t(h[1]) << 16) | (std::uint32_t(h[2]) << 8) | h[3];
#endif
        }
        return r32_mapped(a);
    }
    void w8(std::uint32_t a, std::uint8_t v) {
        SPE_TRAP_CHECK(((a & 0x0fffffffu) - trap_lo) < trap_hi - trap_lo, a, 1);
        if (std::uint8_t* h = paged(a, 1)) { mark_vdp2(a); h[0] = v; }
        else w8_mapped(a, v);
    }
    void w16(std::uint32_t a, std::uint16_t v) {
        SPE_TRAP_CHECK(((a & 0x0fffffffu) + 1 - trap_lo) < trap_hi - trap_lo + 1, a, 2);
        if (std::uint8_t* h = paged(a, 2)) {
            mark_vdp2(a);
#if SPE_LE_FAST
            const std::uint16_t x = __builtin_bswap16(v);
            std::memcpy(h, &x, 2);
#else
            h[0] = std::uint8_t(v >> 8), h[1] = std::uint8_t(v);
#endif
        } else w16_mapped(a, v);
    }
    void w32(std::uint32_t a, std::uint32_t v) {
        SPE_TRAP_CHECK(((a & 0x0fffffffu) + 3 - trap_lo) < trap_hi - trap_lo + 3, a, 4);
        if (std::uint8_t* h = paged(a, 4)) {
            mark_vdp2(a);
#if SPE_LE_FAST
            const std::uint32_t x = __builtin_bswap32(v);
            std::memcpy(h, &x, 4);
#else
            h[0] = std::uint8_t(v >> 24), h[1] = std::uint8_t(v >> 16), h[2] = std::uint8_t(v >> 8),
            h[3] = std::uint8_t(v);
#endif
        } else w32_mapped(a, v);
    }

    // VDP2 VRAM (by 1 KB) / CRAM written since the display last latched them (Machine::vblank_out copies only what changed there).
    // Every write path ends in Memory (the inline writes, the mapped ones, host() for DMA and file loads).
    std::array<std::uint8_t, 512> vdp2_dirty = [] {
        std::array<std::uint8_t, 512> d;
        d.fill(1);
        return d;
    }();
    bool cram_dirty = true;
    // VDP1 VRAM: the epoch in which each 1 KB block was last written. The PSP renderer keeps converted textures while
    // their blocks are older than the conversion (it moves the epoch on at each list it builds).
    std::array<std::uint32_t, 512> vdp1_written{};
    std::uint32_t vdp1_epoch = 1;
    void dirty_all() {
        vdp2_dirty.fill(1);
        cram_dirty = true;
        vdp1_written.fill(vdp1_epoch);
    }
    void mark_vdp2(std::uint32_t a) {
        if ((a & 0x0FF80000u) == 0x05E00000u) vdp2_dirty[(a >> 10) & 511u] = 1;
        else if ((a & 0x0FF80000u) == 0x05C00000u) vdp1_written[(a >> 10) & 511u] = vdp1_epoch;
        else if ((a & 0x0FFFF000u) == 0x05F00000u) cram_dirty = true;
    }

    // Host pointer to `len` bytes of plain memory at `a` (RAM/VRAM images), or null for I/O or unmapped.
    std::uint8_t* host(std::uint32_t a, std::uint32_t len);

    // Installs the device for [base, base+size) (physical address).
    void map_device(std::uint32_t base, std::unique_ptr<Device> dev);
    Device* device_at(std::uint32_t physical);
    const std::vector<std::unique_ptr<Device>>& devices() const { return devices_; }  // in mapping order

    std::uint8_t* wh_ = nullptr;  // wram_h.data() (set once by the constructor; wram_h is never resized)
    std::vector<std::uint8_t> wram_h, wram_l, vdp1_vram, vdp1_fb, vdp2_vram, vdp2_cram, sound_ram, backup, port_stack;

    // Debug (run --trap-write): a write to [trap_lo, trap_hi) (cached or cache-through address) calls on_trap.
    std::uint32_t trap_lo = 0, trap_hi = 0;
    std::function<void(std::uint32_t address, int size)> on_trap;

    // Unmapped accesses are recorded (and stop the run in strict mode, the default for ported code under test).
    std::vector<MemoryFault> faults;
    bool strict = true;

    static constexpr std::uint32_t physical(std::uint32_t a) {
        // Areas 0x0 (cached) and 0x2 (cache-through) are the same 27-bit bus; others (on-chip 0xFFFFxxxx) are kept.
        const std::uint32_t area = a >> 29;
        return (area == 0 || area == 1) ? (a & 0x07FFFFFF) : a;
    }

private:
    struct Mapping {
        std::uint32_t base, size;
        std::uint8_t* plain;  // RAM image, or null for a device
        Device* dev;
    };
    const Mapping* find(std::uint32_t phys, std::uint32_t len);
    // `len` bytes at `a` in plain memory (a RAM or VRAM image), through the page table, or null (a device, unmapped,
    // on-chip, or an access across a page's end: the mapping list decides those).
    std::uint8_t* paged(std::uint32_t a, std::uint32_t len) {
        // Work RAM high (0x06xxxxxx and its cache-through mirror 0x26xxxxxx): nearly every game access; no page-table
        // loads.
        if ((a & 0xDFF00000u) == 0x06000000u) return wh_ + (a & 0xFFFFFu);
        const std::uint32_t p = physical(a);
        if (p >= kPagedSpan || (p & (kPage - 1)) + len > kPage) return nullptr;
        std::uint8_t* const page = pages_[p >> kPageBits];
        return page ? page + (p & (kPage - 1)) : nullptr;
    }
    // The plain mappings by 4 KiB page of the 27-bit bus (every plain mapping is page-aligned; the first mapping that
    // holds a page wins, as find() decides).
    static constexpr std::uint32_t kPageBits = 12, kPage = 1u << kPageBits, kPagedSpan = 0x08000000;
    std::vector<std::uint8_t*> pages_ = std::vector<std::uint8_t*>(kPagedSpan >> kPageBits, nullptr);
    std::uint8_t r8_mapped(std::uint32_t a);
    std::uint16_t r16_mapped(std::uint32_t a);
    std::uint32_t r32_mapped(std::uint32_t a);
    void w8_mapped(std::uint32_t a, std::uint8_t v);
    void w16_mapped(std::uint32_t a, std::uint16_t v);
    void w32_mapped(std::uint32_t a, std::uint32_t v);
    std::uint32_t io_read(std::uint32_t a, int size);
    void io_write(std::uint32_t a, int size, std::uint32_t v);
    void fault(std::uint32_t a, int size, bool write);

    std::vector<Mapping> maps_;
    std::vector<std::unique_ptr<Device>> devices_;
};

[[noreturn]] void fatal(const std::string& message);  // logs, writes the crash report, exits

// Thrown by fatal() instead while fatal_throws is set (a search that drops the branch and goes on: sat/snapshot.h).
struct FatalError {
    std::string message;
};
inline bool fatal_throws = false;

}  // namespace spe::sat
