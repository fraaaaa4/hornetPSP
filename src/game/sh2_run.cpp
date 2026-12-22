// The functions the port has not translated, run from the disc's own program: the generated stubs (tools/port/draft.py
// gen) hand their address here, and the SH-2 code the boot loaded into work RAM is interpreted. Whatever it calls that
// is ported runs natively, so only the missing function itself is interpreted; the rest of the game does not change.
// Nothing of the game is in this file: without the disc's program in memory there is nothing to run.
#include "game/sh2_run.h"

#include <algorithm>
#include <cstdio>
#include <vector>

#include "game/fixed.h"
#include "game/port.h"
#include "game/sh2_div.h"
#include "sat/machine.h"

namespace spe::game {

namespace {

std::vector<std::uint32_t> g_interpreted;  // sorted: stubs, and ported functions whose results are not in r0

constexpr std::uint32_t kReturn = 0xfffffff0u;                          // the return address of the outermost call
constexpr std::uint32_t kProgram = 0x06003000u, kProgramEnd = 0x06047000u;  // where the program's code lies
constexpr std::uint32_t kHalfField = 150000;                            // instructions in half a field, about
constexpr std::uint32_t kMaxHalves = 2 * 60 * 20;                       // a wait longer than this is a hang

[[noreturn]] void stop(const char* what, std::uint32_t pc, std::uint32_t entry) {
    char buf[128];
    std::snprintf(buf, sizeof buf, "interpreted function f_%08x: %s at 0x%08x (field %llu)", unsigned(entry), what, unsigned(pc),
                  static_cast<unsigned long long>(sat::machine().field));
    sat::fatal(buf);
}

// One bit for each halfword of the program: a ported function starts there and is called natively.
std::vector<std::uint32_t> g_native;
void find_native(const sat::Machine& m) {
    g_native.assign((kProgramEnd - kProgram) / 64 + 1, 0);
    for (auto it = m.code.lower_bound(kProgram); it != m.code.end() && it->first < kProgramEnd; ++it)
        if (!std::binary_search(g_interpreted.begin(), g_interpreted.end(), it->first)) {
            const std::uint32_t i = (it->first - kProgram) >> 1;
            g_native[i >> 5] |= 1u << (i & 31);
        }
}
bool native_at(const sat::Machine& m, std::uint32_t pc) {
    const std::uint32_t i = (pc - kProgram) >> 1;
    if (pc - kProgram < kProgramEnd - kProgram) return (g_native[i >> 5] >> (i & 31)) & 1u;
    return m.code.count(pc) != 0;  // (the BIOS's entries)
}

struct Cpu {
    std::uint32_t r[16] = {};
    std::uint32_t pc = 0, pr = kReturn, gbr = 0, vbr = 0, mach = 0, macl = 0;
    Sh2Div d;  // M, Q and T
    std::uint32_t entry = 0;
    // The division unit (0xffffff00): a write to DVDNT or DVDNTL divides at once.
    std::uint32_t dvsr = 0, dvdnth = 0, dvdntl = 0, dvcr = 0, vcrdiv = 0;

    static bool divider(std::uint32_t a) { return a >= 0xffffff00u && a < 0xffffff40u; }
    std::uint32_t divider_read(std::uint32_t a) const {
        switch (a & 0x1c) {
        case 0x00: return dvsr;
        case 0x08: return dvcr;
        case 0x0c: return vcrdiv;
        case 0x10: case 0x18: return dvdnth;
        default: return dvdntl;
        }
    }
    void divide(std::int64_t n) {
        const std::int32_t by = std::int32_t(dvsr);
        const std::int32_t q = sh2::div64(n, by);
        const std::int64_t rest = n - std::int64_t(q) * by, lim = by < 0 ? -std::int64_t(by) : std::int64_t(by);
        const bool over = (rest < 0 ? -rest : rest) >= lim;  // (a zero divisor too)
        dvdntl = std::uint32_t(q);
        if (!over) dvdnth = std::uint32_t(std::int32_t(rest));
        else dvcr |= 1;
    }
    void divider_write(std::uint32_t a, std::uint32_t v) {
        switch (a & 0x1c) {
        case 0x00: dvsr = v; break;
        case 0x04: dvdnth = std::uint32_t(std::int32_t(v) >> 31), dvdntl = v; divide(std::int32_t(v)); break;
        case 0x08: dvcr = v; break;
        case 0x0c: vcrdiv = v; break;
        case 0x10: case 0x18: dvdnth = v; break;
        default: dvdntl = v; divide(std::int64_t(std::uint64_t(dvdnth) << 32 | v)); break;
        }
    }

    std::uint32_t rb(std::uint32_t a) const { return std::uint32_t(std::int32_t(load<std::int8_t>(a))); }
    std::uint32_t rw(std::uint32_t a) const { return std::uint32_t(std::int32_t(load<std::int16_t>(a))); }
    std::uint32_t rl(std::uint32_t a) const { return divider(a) ? divider_read(a) : load<std::uint32_t>(a); }
    void wb(std::uint32_t a, std::uint32_t v) { store<std::uint8_t>(a, std::uint8_t(v)); }
    void ww(std::uint32_t a, std::uint32_t v) { store<std::uint16_t>(a, std::uint16_t(v)); }
    void wl(std::uint32_t a, std::uint32_t v) {
        if (divider(a)) divider_write(a, v);
        else store<std::uint32_t>(a, v);
    }
    std::uint32_t sr() const { return (d.M ? 0x200u : 0u) | (d.Q ? 0x100u : 0u) | (d.T ? 1u : 0u); }
    void set_sr(std::uint32_t v) { d.M = (v & 0x200) != 0, d.Q = (v & 0x100) != 0, d.T = (v & 1) != 0; }
    void mac(std::int64_t product) {
        const std::uint64_t s = (std::uint64_t(mach) << 32 | macl) + std::uint64_t(product);
        mach = std::uint32_t(s >> 32), macl = std::uint32_t(s);
    }

    // One instruction at `at`; `base` is its PC for PC-relative operands. Returns true on a branch, with its target and
    // whether the next instruction runs first (the delay slot).
    bool step(std::uint32_t at, std::uint32_t base, std::uint32_t& target, bool& delayed);
    void run();
};

bool Cpu::step(std::uint32_t at, std::uint32_t base, std::uint32_t& target, bool& delayed) {
    const std::uint32_t w = load<std::uint16_t>(at);
    const std::uint32_t n = (w >> 8) & 15, m = (w >> 4) & 15, d4 = w & 15, i8 = w & 255;
    std::uint32_t &rn = r[n], &rm = r[m], &r0 = r[0];
    const auto s8 = [](std::uint32_t v) { return std::uint32_t(std::int32_t(std::int8_t(v))); };
    const auto jump = [&](std::uint32_t to, bool slot) { target = to, delayed = slot; return true; };
    const auto bad = [&] { stop("unknown instruction", at, entry); };
    switch (w >> 12) {
    case 0x0:
        switch (d4) {
        case 0x2:
            if (m == 0) rn = sr();
            else if (m == 1) rn = gbr;
            else if (m == 2) rn = vbr;
            else bad();
            return false;
        case 0x3:
            if (m == 0) { pr = at + 4; return jump(at + 4 + rn, true); }
            if (m == 2) return jump(at + 4 + rn, true);
            bad();
        case 0x4: wb(rn + r0, rm); return false;
        case 0x5: ww(rn + r0, rm); return false;
        case 0x6: wl(rn + r0, rm); return false;
        case 0x7: macl = rn * rm; return false;
        case 0x8:
            if (w == 0x0008) d.T = false;
            else if (w == 0x0018) d.T = true;
            else if (w == 0x0028) mach = macl = 0;
            else bad();
            return false;
        case 0x9:
            if (w == 0x0009) return false;
            if (w == 0x0019) { d.div0u(); return false; }
            if (m == 2) { rn = d.T ? 1u : 0u; return false; }
            bad();
        case 0xa:
            if (m == 0) rn = mach;
            else if (m == 1) rn = macl;
            else if (m == 2) rn = pr;
            else bad();
            return false;
        case 0xb:
            if (w == 0x000b) return jump(pr, true);
            bad();
        case 0xc: rn = rb(rm + r0); return false;
        case 0xd: rn = rw(rm + r0); return false;
        case 0xe: rn = rl(rm + r0); return false;
        case 0xf: {
            const std::int32_t a = std::int32_t(rl(rn));
            rn += 4;
            const std::int32_t b = std::int32_t(rl(rm));
            rm += 4;
            mac(std::int64_t(a) * b);
            return false;
        }
        default: bad();
        }
        return false;
    case 0x1: wl(rn + d4 * 4, rm); return false;
    case 0x2:
        switch (d4) {
        case 0x0: wb(rn, rm); return false;
        case 0x1: ww(rn, rm); return false;
        case 0x2: wl(rn, rm); return false;
        case 0x4: { const std::uint32_t v = rm; rn -= 1, wb(rn, v); return false; }
        case 0x5: { const std::uint32_t v = rm; rn -= 2, ww(rn, v); return false; }
        case 0x6: { const std::uint32_t v = rm; rn -= 4, wl(rn, v); return false; }
        case 0x7: d.div0s(rn, rm); return false;
        case 0x8: d.T = (rn & rm) == 0; return false;
        case 0x9: rn &= rm; return false;
        case 0xa: rn ^= rm; return false;
        case 0xb: rn |= rm; return false;
        case 0xc: {
            const std::uint32_t x = rn ^ rm;
            d.T = !(x >> 24) || !(x >> 16 & 255) || !(x >> 8 & 255) || !(x & 255);
            return false;
        }
        case 0xd: rn = rm << 16 | rn >> 16; return false;
        case 0xe: macl = (rn & 0xffffu) * (rm & 0xffffu); return false;
        case 0xf: macl = std::uint32_t(std::int32_t(std::int16_t(rn)) * std::int32_t(std::int16_t(rm))); return false;
        default: bad();
        }
        return false;
    case 0x3:
        switch (d4) {
        case 0x0: d.T = rn == rm; return false;
        case 0x2: d.T = rn >= rm; return false;
        case 0x3: d.T = std::int32_t(rn) >= std::int32_t(rm); return false;
        case 0x4: rn = d.div1(rn, rm); return false;
        case 0x5: { const std::uint64_t p = std::uint64_t(rn) * rm; mach = std::uint32_t(p >> 32), macl = std::uint32_t(p); return false; }
        case 0x6: d.T = rn > rm; return false;
        case 0x7: d.T = std::int32_t(rn) > std::int32_t(rm); return false;
        case 0x8: rn -= rm; return false;
        case 0xa: rn = d.subc(rn, rm); return false;
        case 0xb: { const std::uint32_t a = rn, v = a - rm; d.T = ((a ^ rm) & (a ^ v)) >> 31; rn = v; return false; }
        case 0xc: rn += rm; return false;
        case 0xd: { const std::int64_t p = std::int64_t(std::int32_t(rn)) * std::int32_t(rm); mach = std::uint32_t(std::uint64_t(p) >> 32), macl = std::uint32_t(p); return false; }
        case 0xe: rn = d.addc(rn, rm); return false;
        case 0xf: { const std::uint32_t a = rn, v = a + rm; d.T = (~(a ^ rm) & (a ^ v)) >> 31; rn = v; return false; }
        default: bad();
        }
        return false;
    case 0x4:
        if (d4 == 0xf) {
            const std::int32_t a = std::int32_t(rw(rn));
            rn += 2;
            const std::int32_t b = std::int32_t(rw(rm));
            rm += 2;
            mac(std::int64_t(a) * b);
            return false;
        }
        switch (i8) {
        case 0x00: case 0x20: d.T = rn >> 31; rn <<= 1; return false;
        case 0x10: --rn; d.T = rn == 0; return false;
        case 0x01: d.T = rn & 1; rn >>= 1; return false;
        case 0x11: d.T = std::int32_t(rn) >= 0; return false;
        case 0x21: d.T = rn & 1; rn = std::uint32_t(std::int32_t(rn) >> 1); return false;
        case 0x02: rn -= 4, wl(rn, mach); return false;
        case 0x12: rn -= 4, wl(rn, macl); return false;
        case 0x22: rn -= 4, wl(rn, pr); return false;
        case 0x03: rn -= 4, wl(rn, sr()); return false;
        case 0x13: rn -= 4, wl(rn, gbr); return false;
        case 0x23: rn -= 4, wl(rn, vbr); return false;
        case 0x04: d.T = rn >> 31; rn = rn << 1 | rn >> 31; return false;
        case 0x24: rn = d.rotcl(rn); return false;
        case 0x05: d.T = rn & 1; rn = rn >> 1 | rn << 31; return false;
        case 0x15: d.T = std::int32_t(rn) > 0; return false;
        case 0x25: { const std::uint32_t t = d.T ? 0x80000000u : 0u; d.T = rn & 1; rn = rn >> 1 | t; return false; }
        case 0x06: mach = rl(rn); rn += 4; return false;
        case 0x16: macl = rl(rn); rn += 4; return false;
        case 0x26: pr = rl(rn); rn += 4; return false;
        case 0x07: set_sr(rl(rn)); rn += 4; return false;
        case 0x17: gbr = rl(rn); rn += 4; return false;
        case 0x27: vbr = rl(rn); rn += 4; return false;
        case 0x08: rn <<= 2; return false;
        case 0x18: rn <<= 8; return false;
        case 0x28: rn <<= 16; return false;
        case 0x09: rn >>= 2; return false;
        case 0x19: rn >>= 8; return false;
        case 0x29: rn >>= 16; return false;
        case 0x0a: mach = rn; return false;
        case 0x1a: macl = rn; return false;
        case 0x2a: pr = rn; return false;
        case 0x0b: pr = at + 4; return jump(rn, true);
        case 0x2b: return jump(rn, true);
        case 0x1b: { const std::uint32_t v = rb(rn) & 255u; d.T = v == 0; wb(rn, v | 0x80); return false; }
        case 0x0e: set_sr(rn); return false;
        case 0x1e: gbr = rn; return false;
        case 0x2e: vbr = rn; return false;
        default: bad();
        }
        return false;
    case 0x5: rn = rl(rm + d4 * 4); return false;
    case 0x6:
        switch (d4) {
        case 0x0: rn = rb(rm); return false;
        case 0x1: rn = rw(rm); return false;
        case 0x2: rn = rl(rm); return false;
        case 0x3: rn = rm; return false;
        case 0x4: { const std::uint32_t v = rb(rm); if (n != m) rm += 1; rn = v; return false; }
        case 0x5: { const std::uint32_t v = rw(rm); if (n != m) rm += 2; rn = v; return false; }
        case 0x6: { const std::uint32_t v = rl(rm); if (n != m) rm += 4; rn = v; return false; }
        case 0x7: rn = ~rm; return false;
        case 0x8: rn = (rm & 0xffff0000u) | (rm & 255u) << 8 | (rm >> 8 & 255u); return false;
        case 0x9: rn = rm << 16 | rm >> 16; return false;
        case 0xa: { const std::uint32_t x = 0u - rm, v = x - (d.T ? 1u : 0u); d.T = 0u < x || x < v; rn = v; return false; }
        case 0xb: rn = 0u - rm; return false;
        case 0xc: rn = rm & 255u; return false;
        case 0xd: rn = rm & 0xffffu; return false;
        case 0xe: rn = s8(rm); return false;
        default: rn = std::uint32_t(std::int32_t(std::int16_t(rm))); return false;
        }
    case 0x7: rn += s8(i8); return false;
    case 0x8:
        switch (n) {
        case 0x0: wb(rm + d4, r0); return false;
        case 0x1: ww(rm + d4 * 2, r0); return false;
        case 0x4: r0 = rb(rm + d4); return false;
        case 0x5: r0 = rw(rm + d4 * 2); return false;
        case 0x8: d.T = r0 == s8(i8); return false;
        case 0x9: return d.T ? jump(at + 4 + s8(i8) * 2, false) : false;
        case 0xb: return d.T ? false : jump(at + 4 + s8(i8) * 2, false);
        case 0xd: return d.T ? jump(at + 4 + s8(i8) * 2, true) : false;
        case 0xf: return d.T ? false : jump(at + 4 + s8(i8) * 2, true);
        default: bad();
        }
        return false;
    case 0x9: rn = rw(base + i8 * 2); return false;
    case 0xa: return jump(at + 4 + (std::uint32_t(std::int32_t(w << 20) >> 20)) * 2, true);
    case 0xb: pr = at + 4; return jump(at + 4 + (std::uint32_t(std::int32_t(w << 20) >> 20)) * 2, true);
    case 0xc:
        switch (n) {
        case 0x0: wb(gbr + i8, r0); return false;
        case 0x1: ww(gbr + i8 * 2, r0); return false;
        case 0x2: wl(gbr + i8 * 4, r0); return false;
        case 0x4: r0 = rb(gbr + i8); return false;
        case 0x5: r0 = rw(gbr + i8 * 2); return false;
        case 0x6: r0 = rl(gbr + i8 * 4); return false;
        case 0x7: r0 = (base & ~3u) + i8 * 4; return false;
        case 0x8: d.T = (r0 & i8) == 0; return false;
        case 0x9: r0 &= i8; return false;
        case 0xa: r0 ^= i8; return false;
        case 0xb: r0 |= i8; return false;
        case 0xc: d.T = (rb(gbr + r0) & i8) == 0; return false;
        case 0xd: wb(gbr + r0, rb(gbr + r0) & i8); return false;
        case 0xe: wb(gbr + r0, rb(gbr + r0) ^ i8); return false;
        case 0xf: wb(gbr + r0, rb(gbr + r0) | i8); return false;
        default: bad();
        }
        return false;
    case 0xd: rn = rl((base & ~3u) + i8 * 4); return false;
    case 0xe: rn = s8(i8); return false;
    default: bad();
    }
    return false;
}

void Cpu::run() {
    sat::Machine& mc = sat::machine();
    std::uint32_t count = 0, halves = 0;
    while (pc != kReturn) {
        // A ported function's start, reached by a call, a jump or by running on into it: it runs natively and returns.
        if (pc != entry && native_at(mc, pc)) {
            for (std::uint32_t k = 0; k < 4; ++k)
                g_stack_args[k] = r[15] + 4 * k + 4 <= sat::kPortStackBase + sat::kPortStackSize ? rl(r[15] + 4 * k) : 0;
            g_stack_args_set = true;
            const std::uint32_t was = mc.port_sp;
            mc.port_sp = r[15];
            r[0] = mc.call(pc, r[4], r[5], r[6], r[7]);
            mc.port_sp = was;
            g_stack_args_set = false;
            pc = pr;
            count = halves = 0;
            continue;
        }
        if (pc < kProgram || pc >= kProgramEnd || (pc & 1)) stop("left the program", pc, entry);
        std::uint32_t target = 0;
        bool delayed = false;
        const std::uint32_t at = pc;
        if (!step(at, at + 4, target, delayed)) {
            pc = at + 2;
        } else {
            if (delayed) {  // the slot's PC-relative operands count from the branch's target
                std::uint32_t t2 = 0;
                bool d2 = false;
                if (step(at + 2, target + 2, t2, d2)) stop("a branch in a delay slot", at + 2, entry);
            }
            pc = target;
        }
        // A loop that waits for an interrupt handler: time goes on, half a field at a time.
        if (++count >= kHalfField) {
            count = 0;
            if (++halves > kMaxHalves) stop("does not return", pc, entry);
            if (!mc.vblank_out_done) mc.vblank_out();
            else mc.vblank();
        }
    }
}

}  // namespace

void sh2_interpret(std::uint32_t address) {
    g_interpreted.insert(std::lower_bound(g_interpreted.begin(), g_interpreted.end(), address), address);
}

// The ports whose originals do not take r4..r7 and the stack, or do not answer in r0 (functions.h, "fixed"): called with
// the registers interpreted code sets up they would read the wrong ones, so their own code runs there too.
void sh2_interpret_unusual(const sat::Machine& m) {
    static constexpr std::uint32_t kUnusual[] = {
        0x06008460, 0x060084ca, 0x06028654, 0x0602e450, 0x0602e4bc, 0x0602eccc, 0x0602f71c, 0x0603072e, 0x06030a9c,
        0x06030b68, 0x06030dfe, 0x06031340, 0x0603136e, 0x0603253c, 0x06032584, 0x0603268c, 0x06032d90, 0x06032e18,
        0x06032e6c, 0x06032ea4, 0x06034000, 0x06034168, 0x0603449c, 0x06034560, 0x0603458c, 0x06034640, 0x060346c0};
    const auto add = [](std::uint32_t a) {
        if (!std::binary_search(g_interpreted.begin(), g_interpreted.end(), a)) sh2_interpret(a);
    };
    for (const std::uint32_t a : kUnusual) add(a);
    // The compiler's own helpers (divisions, shifts, copies, doubles): operands in r0..r2 or on the stack.
    for (auto it = m.code.lower_bound(0x06034f78); it != m.code.end() && it->first < 0x06036000; ++it) add(it->first);
}

std::uint32_t sh2_run(std::uint32_t address, const std::uint32_t* args, int count) {
    sat::Machine& mc = sat::machine();
    struct Sp {
        std::uint32_t& sp;
        std::uint32_t was;
        ~Sp() { sp = was; }
    } keep{mc.port_sp, mc.port_sp};
    if (mc.port_sp < sat::kPortStackBase + 0x1000) sat::fatal("port stack overflow");
    if (g_native.empty()) find_native(mc);
    Cpu c;
    c.entry = c.pc = address;
    c.r[15] = mc.port_sp & ~3u;
    for (int i = count - 1; i >= 4; --i) c.r[15] -= 4, store<std::uint32_t>(c.r[15], args[i]);
    for (int i = 0; i < count && i < 4; ++i) c.r[4 + i] = args[i];
    c.run();
    return c.r[0];
}

}  // namespace spe::game
