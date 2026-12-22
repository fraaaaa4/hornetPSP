// The game's fixed-point maths: the SH-2 multiply-accumulate and divide-unit behaviour its 16.16 code is built on.
// Modelled on Stratos's src/game/fixed.h (the owner's own code). Game helpers, not hardware access.
#pragma once

#include <cstdint>
#include <climits>

namespace spe::game::sh2 {

// The middle 32 bits of a 64-bit MAC sum (xtrct MACH,MACL with S = 0): bits 47..16 of the sum.
inline std::int32_t mid(std::int64_t sum) { return std::int32_t(std::uint32_t(std::uint64_t(sum) >> 16)); }

// mid(a0 b0 + a1 b1 + a2 b2), wrapping at 64 bits as the MAC does. On the PSP one row stays in HI/LO from the first product
// to the last: the compiler interleaves several sums and moves each in and out of HI/LO between products.
__attribute__((always_inline)) inline std::int32_t mac3(std::int32_t a0, std::int32_t b0, std::int32_t a1, std::int32_t b1,
                                                        std::int32_t a2, std::int32_t b2) {
#if defined(__PSP__) && defined(__mips__)
    std::uint32_t lo, hi;
    __asm__("mult %2, %3\n\tmadd %4, %5\n\tmadd %6, %7\n\tmflo %0\n\tmfhi %1\n\tsrl %0, %0, 16\n\tins %0, %1, 16, 16"
            : "=&r"(lo), "=&r"(hi) : "r"(a0), "r"(b0), "r"(a1), "r"(b1), "r"(a2), "r"(b2) : "hi", "lo");
    return std::int32_t(lo);
#else
    return mid(std::int64_t(std::uint64_t(std::int64_t(a0) * b0) + std::uint64_t(std::int64_t(a1) * b1) + std::uint64_t(std::int64_t(a2) * b2)));
#endif
}

// dmuls.l a,b then xtrct MACH,MACL: the middle 32 bits of the product (a 16.16 multiply).
inline std::int32_t fixmul(std::int32_t a, std::int32_t b) { return mid(std::int64_t(a) * b); }

// dmuls.l a,b then sts MACH: the high 32 bits of the product.
inline std::int32_t mul_high(std::int32_t a, std::int32_t b) { return std::int32_t((std::int64_t(a) * b) >> 32); }

// The division unit (DVSR 0xFFFFFF00, DVDNTH/DVDNTL 0xFFFFFF10/14): signed 64 / 32, quotient truncated towards zero.
// An overflow (or a zero divisor) leaves the largest value of the dividend's sign, as the unit does.
inline std::int32_t div64(std::int64_t dividend, std::int32_t divisor) {
    const bool negative = (dividend < 0) != (divisor < 0);
    if (divisor == 0) return negative ? INT32_MIN : INT32_MAX;
    // On 32-bit hosts (the PSP) a 64-bit divide is a slow library loop: divide the magnitudes with 32-bit divides
    // (Hacker's Delight divlu: 64 / 32 -> 32 when the high word is below the divisor), the result identical.
    const std::uint64_t un = dividend < 0 ? 0 - std::uint64_t(dividend) : std::uint64_t(dividend);
    const std::uint32_t d = divisor < 0 ? 0u - std::uint32_t(divisor) : std::uint32_t(divisor);
    const std::uint32_t u1 = std::uint32_t(un >> 32), u0 = std::uint32_t(un);
    std::uint32_t q;
    if (u1 == 0) {
        q = u0 / d;
    } else if (u1 >= d) {
        return negative ? INT32_MIN : INT32_MAX;  // the quotient needs more than 32 bits
    } else {
        const std::uint32_t s = std::uint32_t(__builtin_clz(d));
        const std::uint32_t v = d << s, vn1 = v >> 16, vn0 = v & 0xffffu;
        const std::uint32_t un32 = s ? (u1 << s) | (u0 >> (32 - s)) : u1, un10 = u0 << s;
        const std::uint32_t un1 = un10 >> 16, un0 = un10 & 0xffffu;
        std::uint32_t q1 = un32 / vn1, rhat = un32 - q1 * vn1;
        while (q1 >= 65536u || q1 * vn0 > 65536u * rhat + un1) {
            --q1, rhat += vn1;
            if (rhat >= 65536u) break;
        }
        const std::uint32_t un21 = un32 * 65536u + un1 - q1 * v;
        std::uint32_t q0 = un21 / vn1;
        rhat = un21 - q0 * vn1;
        while (q0 >= 65536u || q0 * vn0 > 65536u * rhat + un0) {
            --q0, rhat += vn1;
            if (rhat >= 65536u) break;
        }
        q = q1 * 65536u + q0;
    }
    if (negative) return q > 0x80000000u ? INT32_MIN : std::int32_t(0u - q);
    return q > 0x7fffffffu ? INT32_MAX : std::int32_t(q);
}

// round(sqrt(n)) for 0 <= n < 2^62, in integers (a float estimate, one Newton step, then exact).
inline std::int32_t isqrt_round(std::int64_t n) {
    if (n <= 0) return 0;
    std::int64_t r = std::int64_t(__builtin_sqrtf(float(n)));
    if (r < 1) r = 1;
    if (r > 0x7fffffff) r = 0x7fffffff;
    r = (r + div64(n, std::int32_t(r))) >> 1;
    while (r * r > n) --r;
    while ((r + 1) * (r + 1) <= n) ++r;
    return std::int32_t(n - r * r > r ? r + 1 : r);
}

// A 16.16 value shifted up 16 bits for the division unit (the dividend of a 16.16 divide).
inline std::int64_t widen(std::int32_t v) { return std::int64_t(v) * 65536; }

}  // namespace spe::game::sh2
