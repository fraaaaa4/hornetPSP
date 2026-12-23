// Support for ported game code (docs/decisions/0001): the game's data lives in the Saturn memory image, so a
// pointer is a Saturn address (Ptr<T>) and a dereference is a big-endian load/store through Ref<T>.
// Ghidra's type names and helper operations are provided so a port reads like its decompiled source.
#pragma once

#include <cstdint>
#include <cstring>
#include <type_traits>

#include "sat/machine.h"

namespace spe::game {

// Ghidra's type names (SH-2: char signed, int/long 32-bit).
using undefined = std::uint8_t;
using undefined1 = std::uint8_t;
using undefined2 = std::uint16_t;
using undefined3 = std::uint32_t;
using undefined4 = std::uint32_t;
using undefined8 = std::uint64_t;
using byte = std::uint8_t;
using ushort = std::uint16_t;
using uint = std::uint32_t;
using uint3 = std::uint32_t;  // a 3-byte unsigned value (Daytona's export has one)
using ulong = std::uint32_t;
using longlong = std::int64_t;
using ulonglong = std::uint64_t;
using sbyte = std::int8_t;
using uchar = std::uint8_t;
struct code {};  // functions: Ptr<code> holds a code address

// (The machine is one object for the whole run: its memory is found once, not with a call at every access; Stratos's
// performance survey, 2026-12-13.)
inline sat::Memory& mem() {
    if (__builtin_expect(!sat::g_mem_instance, 0)) (void)sat::machine();  // (constructs the machine, and its Memory, on first use)
    return *sat::g_mem_instance;  // a global pointer: no function-local static guard at every access
}

template <class T>
struct Ptr;

template <class T>
struct IsPtr : std::false_type {};
template <class T>
struct IsPtr<Ptr<T>> : std::true_type {};

// Calls through a code address (function pointers stored in the image, jump tables, BIOS vectors).
std::uint32_t call(std::uint32_t address, std::uint32_t r4 = 0, std::uint32_t r5 = 0, std::uint32_t r6 = 0,
                   std::uint32_t r7 = 0);

template <class V>
std::uint32_t to_u32(V v) {
    if constexpr (IsPtr<V>::value) return v.addr;
    else return static_cast<std::uint32_t>(v);
}

// What a Ptr<code> dereferences to, so the decompiler's (*(code *)x)(args) reads the same in the port.
struct CodeRef {
    std::uint32_t addr;
    template <class... A>
    std::uint32_t operator()(A... a) const {
        static_assert(sizeof...(A) <= 4, "r4..r7 only");
        std::uint32_t r[4] = {};
        std::size_t i = 0;
        ((r[i++] = to_u32(a)), ...);
        return call(addr, r[0], r[1], r[2], r[3]);
    }
};

// Byte size of a value of type T in the memory image.
template <class T>
constexpr int image_size() {
    if constexpr (IsPtr<T>::value) return 4;
    else return int(sizeof(T));
}

// Work RAM high (0x06xxxxxx and its cache-through mirror 0x26xxxxxx) holds nearly everything the game touches: reached
// straight from a global base pointer (one compare, one add, one load), big-endian by a byte swap. Everything else goes
// through Memory. (PSP, or any build with SPE_FAST_WH: the debug write trap is not armed there.)
#if defined(__PSP__) || defined(SPE_FAST_WH)
#define SPE_GAME_FAST_WH 1
#else
#define SPE_GAME_FAST_WH 0
#endif

#if SPE_GAME_FAST_WH
__attribute__((always_inline)) inline bool in_wh(std::uint32_t a) { return (a & 0xDFF00000u) == 0x06000000u; }
__attribute__((always_inline)) inline std::uint8_t* wh_ptr(std::uint32_t a) { return sat::g_wh_base + (a & 0xFFFFFu); }
// In WRAM-H and aligned to N bytes, in the one mask-and-compare the range test already was. An aligned access is a single
// lh/lw/sh/sw on the PSP (a memcpy of unknown alignment is an lwl/lwr pair, two instructions and a dependency); an
// unaligned one fails the test and takes the old memcpy path, so nothing can fault. (The SH-2 itself requires aligned
// 16/32-bit accesses, so the game's own accesses all take the fast path.)
template <int N>
__attribute__((always_inline)) inline bool in_wh_aligned(std::uint32_t a) { return (a & (0xDFF00000u | std::uint32_t(N - 1))) == 0x06000000u; }
template <int N>
__attribute__((always_inline)) inline std::uint8_t* wh_ptr_aligned(std::uint32_t a) {
    return static_cast<std::uint8_t*>(__builtin_assume_aligned(sat::g_wh_base + (a & 0xFFFFFu), N));
}
#endif

// The accesses that miss work RAM high, out of line: inlined, each one carried its own page-table walk, and the game's
// code is many times the PSP's 16 KB instruction cache.
__attribute__((noinline)) std::uint32_t slow_load(std::uint32_t a, int size);
__attribute__((noinline)) void slow_store(std::uint32_t a, std::uint32_t v, int size);

template <class T>
__attribute__((always_inline)) inline T load(std::uint32_t a) {
    if constexpr (IsPtr<T>::value) {
        return T(load<std::uint32_t>(a));
    } else if constexpr (sizeof(T) == 8) {
        return T((std::uint64_t(load<std::uint32_t>(a)) << 32) | load<std::uint32_t>(a + 4));
    } else {
#if SPE_GAME_FAST_WH
        if constexpr (sizeof(T) == 1) {
            if (__builtin_expect(in_wh(a), 1)) return T(*wh_ptr(a));
        } else if constexpr (sizeof(T) == 2) {
            if (__builtin_expect(in_wh_aligned<2>(a), 1)) {
                std::uint16_t v;
                std::memcpy(&v, wh_ptr_aligned<2>(a), 2);
                return T(__builtin_bswap16(v));
            }
        } else {
            if (__builtin_expect(in_wh_aligned<4>(a), 1)) {
                std::uint32_t v;
                std::memcpy(&v, wh_ptr_aligned<4>(a), 4);
                return T(__builtin_bswap32(v));
            }
        }
#endif
#if SPE_GAME_FAST_WH
        return T(slow_load(a, int(sizeof(T))));
#else
        if constexpr (sizeof(T) == 1) return T(mem().r8(a));
        else if constexpr (sizeof(T) == 2) return T(mem().r16(a));
        else return T(mem().r32(a));
#endif
    }
}

template <class T>
__attribute__((always_inline)) inline void store(std::uint32_t a, T v) {
    if constexpr (IsPtr<T>::value) {
        store<std::uint32_t>(a, v.addr);
    } else if constexpr (sizeof(T) == 8) {
        store<std::uint32_t>(a, std::uint32_t(std::uint64_t(v) >> 32));
        store<std::uint32_t>(a + 4, std::uint32_t(v));
    } else {
#if SPE_GAME_FAST_WH
        if constexpr (sizeof(T) == 1) {
            if (__builtin_expect(in_wh(a), 1)) {
                *wh_ptr(a) = std::uint8_t(v);
                return;
            }
        } else if constexpr (sizeof(T) == 2) {
            if (__builtin_expect(in_wh_aligned<2>(a), 1)) {
                const std::uint16_t x = __builtin_bswap16(std::uint16_t(v));
                std::memcpy(wh_ptr_aligned<2>(a), &x, 2);
                return;
            }
        } else {
            if (__builtin_expect(in_wh_aligned<4>(a), 1)) {
                const std::uint32_t x = __builtin_bswap32(std::uint32_t(v));
                std::memcpy(wh_ptr_aligned<4>(a), &x, 4);
                return;
            }
        }
#endif
#if SPE_GAME_FAST_WH
        slow_store(a, std::uint32_t(v), int(sizeof(T)));
#else
        if constexpr (sizeof(T) == 1) mem().w8(a, std::uint8_t(v));
        else if constexpr (sizeof(T) == 2) mem().w16(a, std::uint16_t(v));
        else mem().w32(a, std::uint32_t(v));
#endif
    }
}

#if SPE_GAME_FAST_WH
// The same from work RAM to the background memory (0x05e00000), in game.cpp: only the words that change are written.
bool copy_to_vdp2(std::uint32_t dst, std::uint32_t src, std::uint32_t n);
#endif
// A copy of `n` bytes inside work RAM high that does not overlap: the image is big-endian either way, so the bytes
// move as they are. False when the ranges are not that (the caller's element loop then runs as before).
inline bool fast_copy(std::uint32_t dst, std::uint32_t src, std::uint32_t n) {
#if SPE_GAME_FAST_WH
    if (in_wh(dst) && in_wh(src) && n <= 0x100000u && (dst & 0xFFFFFu) + n <= 0x100000u && (src & 0xFFFFFu) + n <= 0x100000u) {
        const std::uint32_t d = dst & 0xFFFFFu, s = src & 0xFFFFFu;
        if (d + n <= s || s + n <= d) {
            std::memcpy(sat::g_wh_base + d, sat::g_wh_base + s, n);
            return true;
        }
    }
    if ((dst & 0x0ff80001u) == 0x05e00000u && n >= 8) return copy_to_vdp2(dst, src, n);
#else
    (void)dst, (void)src, (void)n;
#endif
    return false;
}

// An lvalue in the image.
template <class T>
struct Ref {
    std::uint32_t addr;
    operator T() const { return load<T>(addr); }
    T get() const { return load<T>(addr); }
    Ref& operator=(T v) { store<T>(addr, v); return *this; }
    Ref& operator=(const Ref& o) { store<T>(addr, o.get()); return *this; }
    template <class U, std::enable_if_t<std::is_arithmetic_v<U> && std::is_arithmetic_v<T>, int> = 0>
    Ref& operator=(U v) { store<T>(addr, T(v)); return *this; }
    // A pointer stored into an integer or another pointer type: its address (the decompiler mixes them freely).
    template <class U, std::enable_if_t<IsPtr<U>::value && !std::is_same_v<U, T>, int> = 0>
    Ref& operator=(U p) {
        if constexpr (IsPtr<T>::value) store<T>(addr, T(p.addr));
        else store<T>(addr, T(p.addr));
        return *this;
    }
    template <class U>
    Ref& operator+=(U v) { return *this = T(get() + v); }
    template <class U>
    Ref& operator-=(U v) { return *this = T(get() - v); }
    template <class U>
    Ref& operator|=(U v) { return *this = T(get() | v); }
    template <class U>
    Ref& operator&=(U v) { return *this = T(get() & v); }
    template <class U>
    Ref& operator^=(U v) { return *this = T(get() ^ v); }
    template <class U>
    Ref& operator<<=(U v) { return *this = T(get() << v); }
    template <class U>
    Ref& operator>>=(U v) { return *this = T(get() >> v); }
    Ref& operator++() { return *this = T(get() + 1); }
    Ref& operator--() { return *this = T(get() - 1); }
    T operator++(int) { T old = get(); *this = T(old + 1); return old; }
    T operator--(int) { T old = get(); *this = T(old - 1); return old; }
    Ptr<T> operator&() const;
    // Pointer-typed lvalues forward pointer operations.
    template <class U = T, std::enable_if_t<IsPtr<U>::value, int> = 0>
    auto operator*() const { return *get(); }
    template <class U = T, std::enable_if_t<IsPtr<U>::value, int> = 0>
    auto operator[](std::int32_t i) const { return get()[i]; }
};

// A Saturn address typed as pointing at T. Arithmetic scales by the image size of T, as in C.
template <class T>
struct Ptr {
    std::uint32_t addr = 0;
    constexpr Ptr() = default;
    constexpr explicit Ptr(std::uint32_t a) : addr(a) {}
    template <class I, std::enable_if_t<std::is_integral_v<I> && !std::is_same_v<I, std::uint32_t>, int> = 0>
    constexpr explicit Ptr(I a) : addr(std::uint32_t(a)) {}
    template <class U>
    constexpr explicit Ptr(Ptr<U> p) : addr(p.addr) {}
    template <class U>
    explicit Ptr(Ref<U> r) : addr(std::uint32_t(r.get())) {}
    template <class I, std::enable_if_t<std::is_integral_v<I>, int> = 0>
    constexpr explicit operator I() const { return I(addr); }
    constexpr explicit operator bool() const { return addr != 0; }

    static constexpr std::uint32_t step() {
        if constexpr (std::is_same_v<T, code> || std::is_void_v<T>) return 1;
        else return std::uint32_t(image_size<T>());
    }
    CodeRef operator*() const requires(std::is_same_v<T, code>) { return {addr}; }
    Ref<T> operator*() const requires(!std::is_same_v<T, code> && !std::is_void_v<T>) { return {addr}; }
    Ref<T> operator[](std::int32_t i) const requires(!std::is_same_v<T, code> && !std::is_void_v<T>) {
        return {addr + std::uint32_t(i) * step()};
    }
    Ptr operator+(std::int32_t i) const { return Ptr(addr + std::uint32_t(i) * step()); }
    Ptr operator-(std::int32_t i) const { return Ptr(addr - std::uint32_t(i) * step()); }
    std::int32_t operator-(Ptr o) const { return std::int32_t(addr - o.addr) / std::int32_t(step()); }
    Ptr& operator+=(std::int32_t i) { addr += std::uint32_t(i) * step(); return *this; }
    Ptr& operator-=(std::int32_t i) { addr -= std::uint32_t(i) * step(); return *this; }
    Ptr& operator++() { addr += step(); return *this; }
    Ptr& operator--() { addr -= step(); return *this; }
    Ptr operator++(int) { Ptr o = *this; addr += step(); return o; }
    Ptr operator--(int) { Ptr o = *this; addr -= step(); return o; }
    friend bool operator==(Ptr a, Ptr b) { return a.addr == b.addr; }
    friend auto operator<=>(Ptr a, Ptr b) { return a.addr <=> b.addr; }
};

template <class T>
Ptr<T> Ref<T>::operator&() const { return Ptr<T>(addr); }

// Typed views by address (what a Ghidra global or a cast address becomes).
template <class T>
inline Ref<T> G(std::uint32_t a) { return {a}; }
template <class T>
inline Ptr<T> P(std::uint32_t a) { return Ptr<T>(a); }

inline std::uint32_t call(Ptr<code> f, std::uint32_t r4 = 0, std::uint32_t r5 = 0, std::uint32_t r6 = 0,
                          std::uint32_t r7 = 0) {
    return call(f.addr, r4, r5, r6, r7);
}

// One field passes (vblank-out and vblank-in handlers run). Every loop that waits for an interrupt handler to
// change memory calls this in its body; loops polling a device's status need not (devices finish at once).
inline void wait_field() { sat::machine().vblank(); }
// A loop waiting for the vblank-out handler calls this instead: vblank-out ends the vertical blank a few lines
// after vblank-in, so right after a vblank-in wait it comes in the same field.
inline void wait_vblank_out() { sat::machine().vblank_out(); }

// Locals whose address the game keeps or passes on live on a stack in the image (a private region outside the
// Saturn's memories, so RAM comparisons do not see it). Allocations are released when the frame goes away.
class SatStack {
public:
    SatStack() : saved_(sat::machine().port_sp) {}
    ~SatStack() { sat::machine().port_sp = saved_; }
    SatStack(const SatStack&) = delete;
    SatStack& operator=(const SatStack&) = delete;
    template <class T>
    Ptr<T> alloc(std::uint32_t count = 1) {
        std::uint32_t& sp = sat::machine().port_sp;
        sp = (sp - count * std::uint32_t(image_size<T>())) & ~3u;
        if (sp < sat::kPortStackBase) sat::fatal("port stack overflow");
        std::memset(mem().host(sp, count * std::uint32_t(image_size<T>())), 0, count * std::uint32_t(image_size<T>()));
        return Ptr<T>(sp);
    }

private:
    std::uint32_t saved_;
};

// Several results the SH-2 code leaves in registers other than r0 (functions.h is regenerated, so they live here).
struct Sh2Vec { std::int32_t x, y, z; };  // r1, r2, r3 (0x0600c04c, 0x0600bff0)
struct Sh2XZ { std::int32_t x, z; };      // r1 and r3, r2 untouched (0x0600c0a0, 0x0600c08c)
struct GroundAt { std::int32_t kind, dy; std::uint32_t poly; };  // r0, r1, r6 (0x060083ec)
struct Sh2Pair { std::uint32_t a, b; };  // two results: r8 / r9 (0x0601b148), r0 / r1 (0x0601b528)
struct Sh2Rank { std::int32_t r7, r9; };  // r7 = 0 when a time went into a best-times list, r9 its place (0x0602e8ea)
// What a race start countdown state (0x0601312c..0x06013200) leaves for 0x06010710: r5 the model (3, 2, 1, 0 = GO),
// r6 the zoom time (0: nothing drawn).
struct CountdownStep { int digit; int t; };
// 0x06014e90 / 0x06014e96: r8 the BCD byte, r1 the carry out.
struct BcdDigitPair { std::uint32_t sum; std::uint32_t carry; };
// 0x06014f0c / 0x06014f28: r7 the BCD digit pair of a difference, r1 the borrow out (0 or -1).
struct BcdDigitDiff { std::uint32_t diff; std::uint32_t borrow; };

// Stops the run: the port reached a function that is not ported yet (generated stubs in unported.cpp).
[[noreturn]] void unported(std::uint32_t address);

// Ghidra helpers. CONCATab: a bytes of x then b bytes of y; SUBab(x, c): b bytes of x starting at byte c (from the
// least significant end); ZEXT/SEXT widen; CARRY4/SBORROW4 are the flag tests of the add/sub.
template <class X, class Y>
constexpr std::uint64_t concat(X x, Y y, int ybytes) {
    return (std::uint64_t(std::make_unsigned_t<X>(x)) << (8 * ybytes)) |
           (std::uint64_t(std::make_unsigned_t<Y>(y)) & ((ybytes == 8 ? 0 : (std::uint64_t(1) << (8 * ybytes))) - 1));
}
#define SPE_CONCAT(a, b)                                                                 \
    template <class X, class Y>                                                              \
    constexpr auto CONCAT##a##b(X x, Y y) {                                                  \
        return concat(std::make_unsigned_t<std::conditional_t<std::is_integral_v<X>, X, int>>(x), \
                      std::make_unsigned_t<std::conditional_t<std::is_integral_v<Y>, Y, int>>(y), b); \
    }
SPE_CONCAT(1, 1)
SPE_CONCAT(1, 2)
SPE_CONCAT(1, 3)
SPE_CONCAT(2, 1)
SPE_CONCAT(2, 2)
SPE_CONCAT(3, 1)
SPE_CONCAT(4, 4)
SPE_CONCAT(1, 7)
#undef SPE_CONCAT
template <class X>
constexpr std::uint64_t sub_bytes(X x, int from, int count) {
    const std::uint64_t v = std::uint64_t(std::make_unsigned_t<X>(x)) >> (8 * from);
    return count == 8 ? v : v & ((std::uint64_t(1) << (8 * count)) - 1);
}
template <class X> constexpr std::uint8_t SUB41(X x, int c) { return std::uint8_t(sub_bytes(x, c, 1)); }
template <class X> constexpr std::uint16_t SUB42(X x, int c) { return std::uint16_t(sub_bytes(x, c, 2)); }
template <class X> constexpr std::uint8_t SUB21(X x, int c) { return std::uint8_t(sub_bytes(x, c, 1)); }
template <class X> constexpr std::uint32_t SUB84(X x, int c) { return std::uint32_t(sub_bytes(x, c, 4)); }
template <class X> constexpr std::uint8_t SUB81(X x, int c) { return std::uint8_t(sub_bytes(x, c, 1)); }
template <class X> constexpr std::uint32_t ZEXT14(X x) { return std::uint8_t(x); }
template <class X> constexpr std::uint32_t ZEXT24(X x) { return std::uint16_t(x); }
template <class X> constexpr std::uint64_t ZEXT48(X x) { return std::uint32_t(x); }
template <class X> constexpr std::int32_t SEXT14(X x) { return std::int8_t(x); }
template <class X> constexpr std::int32_t SEXT24(X x) { return std::int16_t(x); }
template <class X> constexpr std::int64_t SEXT48(X x) { return std::int32_t(x); }
template <class X, class Y>
constexpr bool CARRY4(X x, Y y) { return std::uint32_t(x) + std::uint32_t(y) < std::uint32_t(x); }
template <class X, class Y>
constexpr bool SBORROW4(X x, Y y) {
    const std::int32_t a = std::int32_t(x), b = std::int32_t(y), r = std::int32_t(std::uint32_t(a) - std::uint32_t(b));
    return ((a ^ b) & (a ^ r)) < 0;
}
template <class X, class Y>
constexpr bool SCARRY4(X x, Y y) {
    const std::int32_t a = std::int32_t(x), b = std::int32_t(y), r = std::int32_t(std::uint32_t(a) + std::uint32_t(b));
    return ((~(a ^ b)) & (a ^ r)) < 0;
}

}  // namespace spe::game
