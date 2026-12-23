#include "snd/scsp.h"

#include <algorithm>
#include <type_traits>

#ifdef __PSP__
#include <pspkernel.h>
#endif
namespace spe::snd {
extern std::uint64_t g_psp_prof_us[4];
extern std::uint32_t g_psp_prof_n, g_psp_prof_act, g_psp_prof_dsp;
}  // namespace spe::snd

namespace spe::snd {

namespace {
// Slot register word offsets.
constexpr int kR0 = 0x00, kSa = 0x02, kLsa = 0x04, kLea = 0x06, kEg1 = 0x08, kEg2 = 0x0A, kTl = 0x0C, kFm = 0x0E,
              kPitch = 0x10, kLfo = 0x12, kSend = 0x16;

// MVOL 0-15 as a gain in 1/256 (master volume curve).
constexpr std::int32_t kMvol[16] = {0, 2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 256};

// OCT: bits 14-11 of the pitch register, 4-bit two's complement.
int signed_oct(std::uint16_t pitch) {
    const int v = (pitch >> 11) & 0x0f;
    return v >= 8 ? v - 16 : v;
}

// LFO wave values at phase p (256 steps a period): ALFO 0..254 (attenuation), PLFO -128..126.
int alfo_wave(int ws, int p, int noise) {
    switch (ws) {
    case 0: return p & 0xfe;
    case 1: return p < 128 ? 0 : 0xfe;
    case 2: return (p < 128 ? 2 * p : 2 * (255 - p)) & 0xfe;
    default: return noise & 0xfe;
    }
}
int plfo_wave(int ws, int p, int noise) {
    switch (ws) {
    case 0: return (p & 0xfe) - 128;
    case 1: return p < 128 ? 126 : -128;
    case 2: return p < 64 ? 2 * p : p < 192 ? 254 - 2 * p : 2 * p - 512;
    default: return int(std::int8_t(noise)) & ~1;
    }
}
}  // namespace

void Scsp::reset() {
    output_now();  // (inside a run: what has played so far)
    regs_ = {};
    slots_ = {};
    stack_ = {};
    lfsr_ = 1;
    t_ = 0;
    dsp_.reset();
    mpro_dirty_ = false;
    active_mask_ = 0;
    lfo_t_.fill(0);
    idle_run_.fill(0);
    noise_hist_.fill(0);
    fm_mask_ = 0;
}

void Scsp::sync_lfo(int s) {
    Slot& sl = slots_[std::size_t(s)];
    const std::uint32_t base = lfo_t_[std::size_t(s)], n = t_ - base;
    if (n == 0) return;
    lfo_t_[std::size_t(s)] = t_;
    const std::uint16_t lfo = reg(s, kLfo);
    if (lfo & 0x8000) {
        sl.lfo_phase = 0;
        sl.lfo_count = 0;
        return;
    }
    const std::uint32_t c = sl.lfo_count;
    if (c >= n) {
        sl.lfo_count = std::uint16_t(c - n);
        return;
    }
    const int f = (lfo >> 10) & 0x1f;
    const std::uint32_t P = std::uint32_t((((8 - (f & 3)) * 128) >> (f >> 2)) - 4), period = P + 1;
    const std::uint32_t rem = n - (c + 1), more = rem / period;  // steps after the first, one every `period` samples
    sl.lfo_phase = std::uint8_t(sl.lfo_phase + 1 + more);
    sl.lfo_count = std::uint16_t(P - rem % period);
    sl.lfo_noise = noise_hist_[(base + c + more * period) & 1023];
}

void Scsp::write8(std::uint32_t a, std::uint8_t v) {
    if (a >= kRegs) return;
    if (run_.on && regs_[a] != v) {  // what plays now was made with what was there
        if (a < 0x400) {
            if ((a & 0x1f) == 0x17 && a >= 0x200 && a < 0x240) output_now();  // (the CD-DA inputs' sends)
            else if (active_mask_ >> (a >> 5) & 1u) slot_now(int(a >> 5));
        } else if (a == 0x401) {
            output_now();
        }
    }
    if (a < 0x400) wake(int(a >> 5));
    else if (a >= 0x700 && a < 0x7c0) dsp_.invalidate();
    if (a < 0x400 && (a & 0x1f) == 0) {
        regs_[a] = std::uint8_t(v & ~0x10);
        if (v & 0x10) key_execute();
        return;
    }
    if (a >= 0x800 && a < 0xC00 && regs_[a] != v) mpro_dirty_ = true;
    regs_[a] = v;
    if (a < 0x400 && (a & 0x1e) == kFm) fm_mask_ = (fm_mask_ & ~(1u << (a >> 5))) | std::uint32_t((reg(int(a >> 5), kFm) >> 12) >= 5) << (a >> 5);
}

void Scsp::write16(std::uint32_t a, std::uint16_t v) {
    write8(a, std::uint8_t(v >> 8));
    write8(a + 1, std::uint8_t(v));
}

void Scsp::write32(std::uint32_t a, std::uint32_t v) {
    write16(a, std::uint16_t(v >> 16));
    write16(a + 2, std::uint16_t(v));
}

// KYONEX: key on the slots with KYONB set that are in release, key off those with KYONB clear that are not.
void Scsp::key_execute() {
    for (int s = 0; s < 32; ++s) {
        const bool kb = (regs_[std::size_t(s) * 0x20] & 0x08) != 0;
        Slot& sl = slots_[std::size_t(s)];
        if (kb && sl.eg == Eg::release) key_on(s);
        else if (!kb && sl.eg != Eg::release) slot_now(s), sl.eg = Eg::release;
    }
}

void Scsp::key_on(int s) {
    slot_now(s);
    wake(s);
    Slot& sl = slots_[std::size_t(s)];
    sl.pos = 0;
    sl.frac = 0;
    sl.ended = false;
    sl.backward = false;
    sl.eg_acc = 0;
    sl.eg_alt = false;
    // Attack from 0x280, or straight to decay 1 when AR plus key scaling reaches 32.
    const std::uint16_t eg1 = reg(s, kEg1), eg2 = reg(s, kEg2);
    const int krs = (eg2 >> 10) & 0x0f;
    const int ks = krs == 0x0f ? 0 : std::clamp(krs + signed_oct(reg(s, kPitch)), 0, 15);
    if ((eg1 & 0x1f) + ks >= 32) {
        sl.level = 0;
        sl.eg = Eg::decay1;
    } else {
        sl.level = 0x280;
        sl.eg = Eg::attack;
    }
}

Scsp::SlotView Scsp::slot(int n) const {
    const Slot& sl = slots_[std::size_t(n)];
    return {sl.eg, sl.level, !sl.ended && sl.level < 0x3c0, sl.pos};
}

// One EG clock period of a sample. Rates: raw 5-bit rate R plus key scaling, r = min(31, R + KS), index e = 2r into
// the manual's tables. Clocks per sample (4 + (e & 3)) * 2^((e >> 2) - 15): decay steps +1 per clock (the time
// from 0 to 0x3C0 then matches the DR table); attack clocks at most every 2 samples with L -= ceil((L + 1) / 2^s),
// s = 4 up to e = 48 and smaller above (matches the AR table). R = 0 never clocks.
void Scsp::step_eg(int s, int ks, std::uint16_t eg1, std::uint16_t eg2) {
    Slot& sl = slots_[std::size_t(s)];
    if (sl.eg == Eg::decay1 && (sl.level >> 5) == ((eg2 >> 5) & 0x1f)) sl.eg = Eg::decay2;
    int raw = 0;
    switch (sl.eg) {
    case Eg::attack: raw = eg1 & 0x1f; break;
    case Eg::decay1: raw = (eg1 >> 6) & 0x1f; break;
    case Eg::decay2: raw = (eg1 >> 11) & 0x1f; break;
    case Eg::release: raw = eg2 & 0x1f; break;
    }
    if (raw == 0) return;
    const int e = 2 * std::min(31, raw + ks);
    std::uint32_t inc = std::uint32_t(4 + (e & 3)) << (e >> 2);
    if (sl.eg == Eg::attack) inc = std::min<std::uint32_t>(inc, 1u << 14);
    sl.eg_acc += inc * std::uint32_t(rep_);
    const std::uint32_t n = sl.eg_acc >> 15;
    sl.eg_acc &= 0x7fff;
    if (n == 0) return;
    if (sl.eg != Eg::attack) {
        sl.level = std::uint16_t(std::min<std::uint32_t>(0x3ff, sl.level + n));
        return;
    }
    for (std::uint32_t k = 0; k < n && sl.level > 0; ++k) {
        int sh = e <= 48 ? 4 : e <= 50 ? 4 : e <= 52 ? 3 : e <= 54 ? 3 : e <= 56 ? 2 : e <= 58 ? 2 : 1;
        if ((e == 50 || e == 54 || e == 58) && sl.eg_alt) --sh;  // odd r: alternate with the next step size
        sl.eg_alt = !sl.eg_alt;
        const int l = sl.level;
        sl.level = std::uint16_t(std::max(0, l - ((l + 1 + (1 << sh) - 1) >> sh)));
    }
    if (sl.level == 0) sl.eg = Eg::decay1;
}

// A sample of slot s at sample index `index` from SA: 8-bit samples << 8, SBCTL XOR, SSCTL source.
std::int32_t Scsp::sample_at(int s, std::int64_t index) const {
    const std::uint16_t r0 = reg(s, kR0);
    const int ssctl = (r0 >> 7) & 3;
    if (ssctl == 1) return std::int16_t(std::uint16_t((lfsr_ & 0xff) << 8));
    if (ssctl >= 2) return 0;
    const std::uint32_t sa = std::uint32_t(r0 & 0x0f) << 16 | reg(s, kSa);
    std::uint16_t v;
    if (r0 & 0x10) {
        v = std::uint16_t(ram_[std::uint32_t(sa + std::uint32_t(index)) & 0x7ffff] << 8);
    } else {
        const std::uint32_t a = std::uint32_t(sa + 2 * std::uint32_t(index)) & 0x7fffe;
        v = std::uint16_t(ram_[a] << 8 | ram_[a + 1]);
    }
    static constexpr std::uint16_t kXor[4] = {0x0000, 0x7fff, 0x8000, 0xffff};
    return std::int16_t(std::uint16_t(v ^ kXor[(r0 >> 9) & 3]));
}

// The sound stack seen from slot s at sample t: source slot (s + offset) mod 32. Offsets 0x1C-0x3B read the latest
// output of the source (this sample's if it has already been computed, else the previous sample's); the others
// read the generation before that. Generations alternate by sample parity.
std::int32_t Scsp::stack_read(int s, int t, int offset) const {
    const int src = (s + offset) & 31;
    const int latest = src < s ? t : t - 1;
    const int gen = (offset >= 0x1c && offset <= 0x3b) ? latest : latest - 1;
    return stack_[std::size_t((gen & 1) * 32 + src)];
}

// A send: level 1-7 (-36..0 dB in 6 dB steps); pan bits 3-0 attenuate one side 3 dB a step (15 = off), bit 4
// clear the left side, set the right.
void Scsp::mix(std::int32_t x, int level, int pan, std::int32_t& sum_l, std::int32_t& sum_r) {
    const std::int32_t v = x >> (7 - level);
    const int n = pan & 0x0f;
    std::int32_t a = n == 0x0f ? 0 : v >> (n >> 1);
    if (n & 1 && n != 0x0f) a = a * 3 / 4;
    if (pan & 0x10) {
        sum_l += v;
        sum_r += a;
    } else {
        sum_l += a;
        sum_r += v;
    }
}

void Scsp::render(std::int32_t& left, std::int32_t& right, std::int16_t cd_left, std::int16_t cd_right) {
    // Noise generator: 17-bit LFSR, feedback bit 0 ^ bit 5 into bit 16, one step a sample.
    lfsr_ = (lfsr_ >> 1) | (((lfsr_ ^ (lfsr_ >> 5)) & 1) << 16);
    noise_hist_[t_ & 1023] = std::uint8_t(lfsr_ >> 3);
    const int t = int(t_ & 0x7fffffff);
    std::int32_t sum_l = 0, sum_r = 0;
#ifdef __PSP__
    const bool prof =
        (t_ & 15) == 0;  // PSP profiling: one render in 16 is timed (slot loop, DSP), the totals are scaled by 16
    const std::uint64_t pt0 = prof ? sceKernelGetSystemTimeWide() : 0;
    std::uint32_t pact = 0;
#endif
    std::array<std::int32_t, 16> mixs;
    if (effects_on_) mixs.fill(0);
    std::uint32_t pending = active_mask_, drop = 0;
    while (pending) {
        const int s = __builtin_ctz(pending);
        pending &= pending - 1;
        Slot& sl = slots_[std::size_t(s)];
        const std::uint16_t tl_reg = reg(s, kTl), lfo = reg(s, kLfo), pitch = reg(s, kPitch);
        const bool sdir = (tl_reg & 0x100) != 0, stwinh = (tl_reg & 0x200) != 0;
        std::int16_t* const stack_slot = &stack_[std::size_t((t & 1) * 32 + s)];

        // LFO: 256 steps a period, each N samples; LFORE holds it at 0.
        if (lfo & 0x8000) {
            sl.lfo_phase = 0;
            sl.lfo_count = 0;
        } else if (rep_ == 1) {
            if (sl.lfo_count == 0) {
                const int f = (lfo >> 10) & 0x1f;
                sl.lfo_count = std::uint16_t((((8 - (f & 3)) * 128) >> (f >> 2)) - 4);
                ++sl.lfo_phase;
                sl.lfo_noise = std::uint8_t(lfsr_ >> 3);
            } else {
                --sl.lfo_count;
            }
        } else if (sl.lfo_count >= std::uint32_t(rep_)) {  // rep_ samples in one go (same result as rep_ single steps)
            sl.lfo_count = std::uint16_t(sl.lfo_count - rep_);
        } else {
            const int f = (lfo >> 10) & 0x1f;
            const std::uint32_t P = std::uint32_t((((8 - (f & 3)) * 128) >> (f >> 2)) - 4), period = P + 1;
            const std::uint32_t rem = std::uint32_t(rep_) - (sl.lfo_count + 1), more = rem / period;
            sl.lfo_phase = std::uint8_t(sl.lfo_phase + 1 + more);
            sl.lfo_count = std::uint16_t(P - rem % period);
            sl.lfo_noise = std::uint8_t(lfsr_ >> 3);
        }

        if (sl.eg == Eg::release && sl.level >= 0x3c0 && !sdir) {
            if (!stwinh) *stack_slot = 0;
            if (++idle_run_[std::size_t(s)] >= 2) drop |= 1u << s;  // both stack generations are clear: leave the mask
            continue;
        }
        idle_run_[std::size_t(s)] = 0;
#ifdef __PSP__
        ++pact;
#endif
        const int oct = signed_oct(pitch);
        const std::uint16_t eg2 = reg(s, kEg2);
        const int krs = (eg2 >> 10) & 0x0f;
        const std::uint16_t eg1 = reg(s, kEg1);
        step_eg(s, krs == 0x0f ? 0 : std::clamp(krs + oct, 0, 15), eg1, eg2);

        // Sample: 6-bit linear interpolation at the play position (plus the FM displacement). The source registers are
        // decoded once for the two fetches.
        std::int32_t smp = 0;
        if (!sl.ended) {
            const std::uint16_t fm = reg(s, kFm);
            const int mdl = fm >> 12;
            const std::uint16_t r0 = reg(s, kR0);
            const int lpctl = (r0 >> 5) & 3;
            const std::uint16_t lsa = reg(s, kLsa), lea = reg(s, kLea);
            const int ssctl = (r0 >> 7) & 3;
            const std::uint32_t sa = std::uint32_t(r0 & 0x0f) << 16 | reg(s, kSa);
            const bool pcm8 = (r0 & 0x10) != 0;
            static constexpr std::uint16_t kXor[4] = {0x0000, 0x7fff, 0x8000, 0xffff};
            const std::uint16_t xr = kXor[(r0 >> 9) & 3];
            // Inaudible (EG silent, not held in attack, no SDIR): the output is 0 whatever the sample, so no fetch.
            const bool silent = !sdir && sl.level >= 0x3c0 && !(sl.eg == Eg::attack && (eg1 & 0x20));
            const auto fetch = [&](std::int64_t index) -> std::int32_t {  // = sample_at(s, index)
                if (silent) return 0;
                if (ssctl == 1) return std::int16_t(std::uint16_t((lfsr_ & 0xff) << 8));
                if (ssctl >= 2) return 0;
                std::uint16_t v;
                if (pcm8) {
                    v = std::uint16_t(ram_[std::uint32_t(sa + std::uint32_t(index)) & 0x7ffff] << 8);
                } else {
                    const std::uint32_t a = std::uint32_t(sa + 2 * std::uint32_t(index)) & 0x7fffe;
                    v = std::uint16_t(ram_[a] << 8 | ram_[a + 1]);
                }
                return std::int16_t(std::uint16_t(v ^ xr));
            };
            std::int32_t s0, s1;
            int f;
            if (mdl >= 5) {
                std::int64_t at = std::int64_t(sl.pos) << 6 | (sl.frac >> 8);
                const std::int64_t xy = std::int64_t(stack_read(s, t, (fm >> 6) & 0x3f)) + stack_read(s, t, fm & 0x3f);
                at += mdl >= 10 ? xy << (mdl - 10) : xy >> (10 - mdl);
                s0 = fetch(at >> 6);
                s1 = fetch((at >> 6) + 1);
                f = int(at & 63);
            } else {
                const std::uint32_t i = sl.pos;
                std::uint32_t j = i + 1;
                if (j > lea) j = lpctl == 1 && lea > lsa ? j - (lea - lsa) : lea;
                s0 = fetch(i);
                s1 = fetch(j);
                f = int((sl.frac >> 8) & 63);  // (the low 6 bits of the position, no FM)
            }
            smp = (s0 * (64 - f) + s1 * f) >> 6;

            // Advance: step ((1024 + FNS + PLFO) << (OCT + 8)) >> 4 in 1/16384 sample (the step fits 32 bits: term <
            // 2^12, shift <= 15; the position stays 64-bit, as a degenerate loop (LEA < LSA) runs past 32 bits).
            const int fns = pitch & 0x3ff;
            int term = 1024 + fns;
            const int plfos = (lfo >> 5) & 7;
            if (plfos)
                term += ((plfo_wave((lfo >> 8) & 3, sl.lfo_phase, sl.lfo_noise) >> (7 - plfos)) * (1024 + fns)) >> 10;
            const std::int32_t step = ((std::max(term, 0) << (oct + 8)) >> 4) * rep_;
            std::int64_t p = (std::int64_t(sl.pos) << 14 | sl.frac) + (sl.backward ? -step : step);
            const std::int64_t top = std::int64_t(lea) << 14, bottom = std::int64_t(lsa) << 14;
            if (!sl.backward && p > top + 0x3fff) {
                switch (lpctl) {
                case 0:
                    sl.ended = true;
                    p = top;
                    break;
                case 1: p = lea > lsa ? p - (top - bottom) : bottom; break;
                default:
                    sl.backward = true;
                    p = std::max(bottom, 2 * top - p);
                    break;
                }
            } else if (sl.backward && p < bottom) {
                if (lpctl == 3) {
                    sl.backward = false;
                    p = std::min(top, 2 * bottom - p);
                } else {
                    p += top - bottom;
                }
            }
            sl.pos = std::uint32_t(p >> 14);
            sl.frac = std::uint32_t(p & 0x3fff);
            // LPSLNK: the attack ends when the play position enters the loop.
            if (sl.eg == Eg::attack && (eg2 & 0x4000) && sl.pos >= lsa) sl.eg = Eg::decay1;
        }

        // Attenuation: EG (level 0 in attack with EGHOLD) + TL * 4 + ALFO, 3/32 dB a unit; SDIR bypasses it.
        std::int32_t out = smp;
        if (!sdir) {
            if (sl.level >= 0x3c0) {
                out = 0;
            } else {
                int att = (sl.eg == Eg::attack && (eg1 & 0x20)) ? 0 : sl.level;
                att += (tl_reg & 0xff) * 4;
                const int alfos = lfo & 7;
                if (alfos) att += alfo_wave((lfo >> 3) & 3, sl.lfo_phase, sl.lfo_noise) >> (7 - alfos);
                att = std::min(att, 0x3ff);
                out = (smp * (127 - (att & 63))) >> (7 + (att >> 6));
            }
        }
        if (!stwinh) *stack_slot = std::int16_t(std::clamp<std::int32_t>(out, -32768, 32767));

        // DSP input: IMXL 1-7 = -36..0 dB into input mix ISEL (24-bit: a full-scale output at 0 dB is << 8).
        if (effects_on_) {
            const std::uint16_t isel = reg(s, 0x14);
            if (isel & 7) mixs[std::size_t((isel >> 3) & 0x0f)] += (out << 8) >> (7 - (isel & 7));
        }

        // Direct send: DISDL 1-7 = -36..0 dB in 6 dB steps; DIPAN attenuates one side 3 dB a step (15 = off),
        // bit 4 clear the left side, set the right.
        const std::uint16_t send = reg(s, kSend);
        const int disdl = send >> 13;
        if (disdl == 0) continue;
        mix(out, disdl, (send >> 8) & 0x1f, sum_l, sum_r);
    }

#ifdef __PSP__
    const std::uint64_t pt1 = prof ? sceKernelGetSystemTimeWide() : 0;
    if (prof) g_psp_prof_us[0] += pt1 - pt0, g_psp_prof_act += pact, ++g_psp_prof_n;
#endif
    // CD-DA: EXTS0/1 (register words 0xEE0/0xEE2), straight out through EFSDL/EFPAN of slots 16/17 on the direct
    // send's scale, and into the DSP below (24-bit domain, as a slot's output at IMXL 7).
    const std::int16_t cd[2] = {cd_left, cd_right};
    for (int n = 0; n < 2; ++n) {
        regs_[0xEE0 + 2 * std::size_t(n)] = std::uint8_t(std::uint16_t(cd[n]) >> 8);
        regs_[0xEE1 + 2 * std::size_t(n)] = std::uint8_t(cd[n]);
        const std::uint8_t r = regs_[std::size_t(16 + n) * 0x20 + 0x17];
        if (r >> 5) mix(cd[n], r >> 5, r & 0x1f, sum_l, sum_r);
    }

    // The effects: the loaded program (recognised again after an MPRO write) on the input mixes and EXTS; its
    // outputs EFREG0-15 return through EFSDL/EFPAN of slots 0-15 (register byte 0x17), on the direct send's scale.
    if (mpro_dirty_) {
        mpro_dirty_ = false;
        dsp_.load(regs_.data());
    }
    if (effects_on_ && dsp_.kind() != DspKind::none) {
        for (auto& m : mixs) m = std::clamp<std::int32_t>(m, -0x800000, 0x7fffff);
        std::array<std::int32_t, 16> efreg{};
        const std::int32_t exts[2] = {std::int32_t(cd_left) << 8, std::int32_t(cd_right) << 8};
#ifdef __PSP__
        const std::uint64_t pd0 = prof ? sceKernelGetSystemTimeWide() : 0;
#endif
        dsp_.run(regs_.data(), mixs.data(), efreg.data(), exts);
#ifdef __PSP__
        if (prof) g_psp_prof_us[1] += sceKernelGetSystemTimeWide() - pd0, ++g_psp_prof_dsp;
#endif
        for (int n = 0; n < 16; ++n) {
            const std::int32_t e = efreg[std::size_t(n)];
            regs_[0xEC0 + 2 * std::size_t(n)] = std::uint8_t(std::uint32_t(e) >> 8);
            regs_[0xEC1 + 2 * std::size_t(n)] = std::uint8_t(e);
            const std::uint8_t r = regs_[std::size_t(n) * 0x20 + 0x17];
            if (r >> 5) mix(e, r >> 5, r & 0x1f, sum_l, sum_r);
        }
    }
    if (drop) {
        active_mask_ &= ~drop;
        for (std::uint32_t d = drop; d; d &= d - 1)
            lfo_t_[std::size_t(__builtin_ctz(d))] = t_ + 1;  // their LFO ran through this sample
    }
    ++t_;
    const std::int64_t mv = std::int64_t(kMvol[regs_[0x401] & 0x0f]) * output_gain_;
    left = std::int32_t(std::clamp<std::int64_t>((sum_l * mv) >> 11, -32768, 32767));
    right = std::int32_t(std::clamp<std::int64_t>((sum_r * mv) >> 11, -32768, 32767));
}

// The clocks of step_eg: `n` of them at rate index `e`.
void Scsp::eg_clock(Slot& sl, int e, std::uint32_t n) {
    if (sl.eg != Eg::attack) {
        sl.level = std::uint16_t(std::min<std::uint32_t>(0x3ff, sl.level + n));
        return;
    }
    for (std::uint32_t k = 0; k < n && sl.level > 0; ++k) {
        int sh = e <= 50 ? 4 : e <= 54 ? 3 : e <= 58 ? 2 : 1;
        if ((e == 50 || e == 54 || e == 58) && sl.eg_alt) --sh;
        sl.eg_alt = !sl.eg_alt;
        const int l = sl.level;
        sl.level = std::uint16_t(std::max(0, l - ((l + (1 << sh)) >> sh)));
    }
    if (sl.level == 0) sl.eg = Eg::decay1;
}

// A stretch of a slot whose level stays and which meets neither end of its wave: `m` samples added to the sums, the last
// two kept for the sound stack.
struct Voice {
    const std::uint8_t* ram;
    std::uint32_t sa;
    std::int32_t p, step;     // the place (14 fraction bits) and its step
    std::int32_t scale, down; // the level: x scale >> down
    int send, pan;            // shift of the direct send (-1: none), and its pan
};
template <int Kind>  // 0 8-bit, 1 16-bit on even places inside sound RAM, 2 any 16-bit
static void play(const Voice& v, int m, std::int32_t* __restrict l, std::int32_t* __restrict r, std::int32_t* last) {
    const std::uint8_t* const ram = v.ram;
    const std::uint32_t sa = v.sa;
    const std::int32_t step = v.step, scale = v.scale, down = v.down;
    std::int32_t p = v.p, before = last[0], out = last[1];
    const auto next = [&]() __attribute__((always_inline)) {
        const std::uint32_t a = std::uint32_t(p) >> 14;
        std::int32_t s0, s1;
        if constexpr (Kind == 0) {
            s0 = std::int8_t(ram[(sa + a) & 0x7ffff]) << 8, s1 = std::int8_t(ram[(sa + a + 1) & 0x7ffff]) << 8;
        } else if constexpr (Kind == 1) {
            const std::uint8_t* const w = ram + sa + 2 * a;
            std::uint16_t w0, w1;
            std::memcpy(&w0, __builtin_assume_aligned(w, 2), 2), std::memcpy(&w1, __builtin_assume_aligned(w + 2, 2), 2);
            s0 = std::int16_t(__builtin_bswap16(w0)), s1 = std::int16_t(__builtin_bswap16(w1));
        } else {
            const std::uint32_t p0 = (sa + 2 * a) & 0x7fffe, p1 = (sa + 2 * a + 2) & 0x7fffe;
            s0 = std::int16_t(std::uint16_t(ram[p0] << 8 | ram[p0 + 1])), s1 = std::int16_t(std::uint16_t(ram[p1] << 8 | ram[p1 + 1]));
        }
        before = out;
        out = (((s0 << 6) + (s1 - s0) * ((p >> 8) & 63)) >> 6) * scale >> down;
        p += step;
    };
    const int send = v.send;
    if (v.pan == 0 && send >= 0) {
        for (int k = 0; k < m; ++k) {
            next();
            const std::int32_t d = out >> send;
            l[k] += d, r[k] += d;
        }
    } else if (send < 0) {
        for (int k = 0; k < m; ++k) next();
    } else {
        const int n = v.pan & 0x0f, shift = n >> 1;
        const bool odd = n & 1 && n != 0x0f, none = n == 0x0f;
        if (v.pan & 0x10) std::swap(l, r);  // (the side that is turned down in `l`)
        for (int k = 0; k < m; ++k) {
            next();
            const std::int32_t d = out >> send;
            std::int32_t a = none ? 0 : d >> shift;
            if (odd) a = a * 3 / 4;
            l[k] += a, r[k] += d;
        }
    }
    last[0] = before, last[1] = out;
}

// The same at half rate (a race on the PSP), where the last bit is not asked for: level, send and pan in one gain a side.
template <int Kind>  // 0 8-bit, 1 16-bit on even places; both inside sound RAM
static void play_half(const Voice& v, int m, std::int32_t* __restrict l, std::int32_t* __restrict r) {
    const int n = v.pan & 0x0f, down = v.down - 7 + v.send;
    if (v.send < 0 || down >= 15) return;
    const std::int32_t loud = v.scale << 8 >> down;  // 32768 = 1
    if (loud < 6) return;                           // (under 6 of 32768: nothing to hear)
    std::int32_t soft = n == 0x0f ? 0 : loud >> (n >> 1);
    if ((n & 1) && n != 0x0f) soft = soft * 3 >> 2;
    if (v.pan & 0x10) std::swap(l, r);  // (the side that is turned down in `l`)
    const std::int32_t step = v.step;
    std::uint32_t p = std::uint32_t(v.p);
    const auto next = [&]() __attribute__((always_inline)) {
        std::int32_t s0, s1;
        const std::int32_t f = std::int32_t(p >> 8 & 63u);
        if constexpr (Kind == 0) {
            const std::uint8_t* const w = v.ram + v.sa + (p >> 14);
            s0 = std::int8_t(w[0]), s1 = std::int8_t(w[1]);
            p += std::uint32_t(step);
            return ((s0 << 6) + (s1 - s0) * f) << 2;
        } else {
            const std::uint8_t* const w = v.ram + v.sa + 2 * (p >> 14);
            std::uint16_t w0, w1;
            std::memcpy(&w0, __builtin_assume_aligned(w, 2), 2), std::memcpy(&w1, __builtin_assume_aligned(w + 2, 2), 2);
            s0 = std::int16_t(__builtin_bswap16(w0)), s1 = std::int16_t(__builtin_bswap16(w1));
            p += std::uint32_t(step);
            return s0 + ((s1 - s0) * f >> 6);
        }
    };
    if (soft == loud) {
        for (int k = 0; k < m; ++k) {
            const std::int32_t d = next() * loud >> 15;
            l[k] += d, r[k] += d;
        }
    } else if (soft == 0) {
        for (int k = 0; k < m; ++k) r[k] += next() * loud >> 15;
    } else {
        for (int k = 0; k < m; ++k) {
            const std::int32_t s = next();
            l[k] += s * soft >> 15, r[k] += s * loud >> 15;
        }
    }
}

// One slot over a block: render()'s slot loop with everything the registers fix decoded once. Wide: the play position
// in 64 bits (loops shorter than a step can carry it past 32).
template <bool Wide>
void Scsp::run_slot(int s, int n, std::uint32_t t0, const std::uint32_t* lfsr, std::int32_t* sum_l, std::int32_t* sum_r) {
    using Pos = std::conditional_t<Wide, std::int64_t, std::int32_t>;
    Slot sl = slots_[std::size_t(s)];
    const std::uint16_t tl_reg = reg(s, kTl), lfo = reg(s, kLfo), pitch = reg(s, kPitch), eg1 = reg(s, kEg1),
                        eg2 = reg(s, kEg2);
    const std::uint16_t r0 = reg(s, kR0), send = reg(s, kSend);
    const bool sdir = (tl_reg & 0x100) != 0, stwinh = (tl_reg & 0x200) != 0;
    const int oct = signed_oct(pitch), krs = (eg2 >> 10) & 0x0f, ks = krs == 0x0f ? 0 : std::clamp(krs + oct, 0, 15);
    const int raws[4] = {eg1 & 0x1f, (eg1 >> 6) & 0x1f, (eg1 >> 11) & 0x1f, eg2 & 0x1f};
    std::uint32_t incs[4];
    int es[4];
    for (int k = 0; k < 4; ++k) {
        es[k] = 2 * std::min(31, raws[k] + ks);
        incs[k] = raws[k] == 0 ? 0u : std::uint32_t(4 + (es[k] & 3)) << (es[k] >> 2);
        if (k == 0) incs[k] = std::min<std::uint32_t>(incs[k], 1u << 14);
        incs[k] *= std::uint32_t(rep_);
    }
    const int dl = (eg2 >> 5) & 0x1f;
    const bool eghold = (eg1 & 0x20) != 0, lpslnk = (eg2 & 0x4000) != 0;
    const int lpctl = (r0 >> 5) & 3, ssctl = (r0 >> 7) & 3;
    const std::uint32_t lsa = reg(s, kLsa), lea = reg(s, kLea), sa = std::uint32_t(r0 & 0x0f) << 16 | reg(s, kSa);
    const bool pcm8 = (r0 & 0x10) != 0;
    static constexpr std::uint16_t kXor[4] = {0x0000, 0x7fff, 0x8000, 0xffff};
    const std::uint16_t xr = kXor[(r0 >> 9) & 3];
    const int fns1 = 1024 + (pitch & 0x3ff), plfos = (lfo >> 5) & 7, alfos = lfo & 7, pws = (lfo >> 8) & 3,
              aws = (lfo >> 3) & 3;
    const std::int32_t step0 = ((fns1 << (oct + 8)) >> 4) * rep_;
    const Pos top = Pos(lea) << 14, bottom = Pos(lsa) << 14;
    const int tl4 = (tl_reg & 0xff) * 4, disdl = send >> 13, pan = (send >> 8) & 0x1f;
    // LFO: stepped per sample only when the slot hears it; else brought up to date at the end.
    const bool lfo_live = plfos || alfos;
    const int f = (lfo >> 10) & 0x1f;
    const std::uint32_t P = std::uint32_t((((8 - (f & 3)) * 128) >> (f >> 2)) - 4);
    const std::uint8_t* const ram = ram_;
    std::uint8_t idle = idle_run_[std::size_t(s)];
    int done = n;
    bool dropped = false;
    const auto lfo_go = [&](std::uint32_t steps, int at) __attribute__((always_inline)) {  // `steps` samples of the chip, the last heard at `at`
        if (sl.lfo_count >= steps) {
            sl.lfo_count = std::uint16_t(sl.lfo_count - steps);
            return;
        }
        std::uint32_t rem = steps - (sl.lfo_count + 1u), more = 0;
        while (rem > P) rem -= P + 1, ++more;
        sl.lfo_phase = std::uint8_t(sl.lfo_phase + 1 + more);
        sl.lfo_count = std::uint16_t(P - rem);
        sl.lfo_noise = std::uint8_t(lfsr[std::size_t(at)] >> 3);
    };
    const auto pitch_step = [&]() -> std::int32_t {
        if (!plfos) return step0;
        const int term = fns1 + (((plfo_wave(pws, sl.lfo_phase, sl.lfo_noise) >> (7 - plfos)) * fns1) >> 10);
        return ((std::max(term, 0) << (oct + 8)) >> 4) * rep_;
    };
    const auto tremolo = [&]() -> int { return alfos ? alfo_wave(aws, sl.lfo_phase, sl.lfo_noise) >> (7 - alfos) : 0; };
    // Most of what plays: a forward wave with nothing that moves by the sample but its place and, now and
    // then, its level and the LFO.
    const bool plain = !Wide && ssctl == 0 && xr == 0 && !sdir && step0 > 0;
    const int send_shift = 7 - disdl;
    for (int i = 0; i < n; ++i) {
        if (lfo_live) {
            if (lfo & 0x8000) sl.lfo_phase = 0, sl.lfo_count = 0;
            else lfo_go(std::uint32_t(rep_), i);
        }
        if (plain && !sl.ended && !sl.backward && sl.level < 0x3c0 && !(sl.eg == Eg::attack && (lpslnk || eghold))) {
            // As many samples as the level stays the same and the place stays short of the wave's last point.
            if (sl.eg == Eg::decay1 && (sl.level >> 5) == dl) sl.eg = Eg::decay2;
            const std::uint32_t inc = incs[int(sl.eg)];
            int m = n - i;
            // Up to the LFO's next step; at half rate (a race) in stretches of 8 samples, a few of its 256 steps at once.
            if (lfo_live && !(lfo & 0x8000)) m = std::min(m, rep_ == 1 ? 1 + int(sl.lfo_count) : 8);
            const std::int32_t step1 = pitch_step();
            if (inc && sl.eg_acc + inc * std::uint32_t(m) >= 0x8000) m = int((0x7fff - sl.eg_acc) / inc);
            std::int32_t p = std::int32_t(sl.pos << 14 | sl.frac);
            const std::int32_t end = std::int32_t(top);
            if (m > 1 && p < end && (std::int64_t(p) + std::int64_t(step1) * (m - 1)) >= end) m = (end - p + step1 - 1) / step1;
            if (m > 1 && step1 > 0x3fff && std::int64_t(p) + std::int64_t(step1) * m > std::int64_t(end) + 0x3fff) m = (end + 0x3fff - p) / step1;
            if (m > 1 && p < end && step1 > 0) {
                const int att = std::min(int(sl.level) + tl4 + tremolo(), 0x3ff), scale = 127 - (att & 63), down = 7 + (att >> 6);
                const bool inside = sa + 2 * std::uint32_t(lea) + 2 <= 0x80000;
                std::int32_t last[2] = {0, 0};
                std::int32_t *l = sum_l + i, *r = sum_r + i;
                const Voice v{ram, sa, p, step1, scale, down, disdl ? send_shift : -1, pan};
                const bool half = rep_ != 1 && inside;  // (`last` stays 0: only slots that hear others read the stack)
                if (half && pcm8) play_half<0>(v, m, l, r);
                else if (half && !(sa & 1)) play_half<1>(v, m, l, r);
                else if (pcm8) play<0>(v, m, l, r, last);
                else if (inside && !(sa & 1)) play<1>(v, m, l, r, last);
                else play<2>(v, m, l, r, last);
                p += step1 * m;
                if (lfo_live && !(lfo & 0x8000)) lfo_go(std::uint32_t((m - 1) * rep_), i + m - 1);
                if (!stwinh) {
                    const std::uint32_t t = t0 + std::uint32_t(i + m - 1);
                    stack_[std::size_t((t & 1) * 32 + std::uint32_t(s))] = std::int16_t(std::clamp<std::int32_t>(last[1], -32768, 32767));
                    stack_[std::size_t(((t ^ 1) & 1) * 32 + std::uint32_t(s))] = std::int16_t(std::clamp<std::int32_t>(last[0], -32768, 32767));
                }
                sl.eg_acc += inc * std::uint32_t(m);
                sl.pos = std::uint32_t(p) >> 14, sl.frac = std::uint32_t(p) & 0x3fff;
                idle = 0;
                i += m - 1;
                continue;
            }
        }
        const std::uint32_t t = t0 + std::uint32_t(i);
        std::int16_t* const stack_slot = &stack_[std::size_t((t & 1) * 32 + std::uint32_t(s))];
        if (sl.eg == Eg::release && sl.level >= 0x3c0 && !sdir) {
            if (!stwinh) *stack_slot = 0;
            if (idle < 255) ++idle;
            if (idle >= 2) {  // out of the mask from the next sample on, as at the end of render()
                done = i + 1, dropped = true;
                break;
            }
            continue;
        }
        idle = 0;
        if (sl.eg == Eg::decay1 && (sl.level >> 5) == dl) sl.eg = Eg::decay2;
        if (const std::uint32_t inc = incs[int(sl.eg)]) {
            sl.eg_acc += inc;
            if (sl.eg_acc >= 0x8000) {
                const std::uint32_t clocks = sl.eg_acc >> 15;
                sl.eg_acc &= 0x7fff;
                eg_clock(sl, es[int(sl.eg)], clocks);
            }
        }
        std::int32_t smp = 0;
        if (!sl.ended) {
            const bool silent = !sdir && sl.level >= 0x3c0 && !(sl.eg == Eg::attack && eghold);
            if (!silent && ssctl <= 1) {
                if (ssctl == 1) {
                    smp = std::int16_t(
                        std::uint16_t((lfsr[std::size_t(i)] & 0xff) << 8));  // (both points: the same value)
                } else {
                    const std::uint32_t a = sl.pos;
                    std::uint32_t b = a + 1;
                    if (b > lea) b = lpctl == 1 && lea > lsa ? b - (lea - lsa) : lea;
                    std::uint32_t v0, v1;
                    if (pcm8) {
                        v0 = std::uint32_t(ram[(sa + a) & 0x7ffff]) << 8, v1 = std::uint32_t(ram[(sa + b) & 0x7ffff])
                                                                               << 8;
                    } else {
                        const std::uint32_t p0 = (sa + 2 * a) & 0x7fffe, p1 = (sa + 2 * b) & 0x7fffe;
                        v0 = std::uint32_t(ram[p0]) << 8 | ram[p0 + 1], v1 = std::uint32_t(ram[p1]) << 8 | ram[p1 + 1];
                    }
                    const std::int32_t s0 = std::int16_t(std::uint16_t(v0 ^ xr)),
                                       s1 = std::int16_t(std::uint16_t(v1 ^ xr));
                    const int fr = int((sl.frac >> 8) & 63);
                    smp = (s0 * (64 - fr) + s1 * fr) >> 6;
                }
            }
            const std::int32_t step = pitch_step();
            Pos p = (Pos(sl.pos) << 14 | Pos(sl.frac)) + (sl.backward ? -step : step);
            if (!sl.backward && p > top + 0x3fff) {
                switch (lpctl) {
                case 0:
                    sl.ended = true;
                    p = top;
                    break;
                case 1: p = lea > lsa ? p - (top - bottom) : bottom; break;
                default:
                    sl.backward = true;
                    p = std::max<Pos>(bottom, top - (p - top));
                    break;
                }
            } else if (sl.backward && p < bottom) {
                if (lpctl == 3) sl.backward = false, p = std::min<Pos>(top, bottom + (bottom - p));
                else p += top - bottom;
            }
            sl.pos = std::uint32_t(p >> 14);
            sl.frac = std::uint32_t(p & 0x3fff);
            if (sl.eg == Eg::attack && lpslnk && sl.pos >= lsa) sl.eg = Eg::decay1;
        }
        std::int32_t out = smp;
        if (!sdir) {
            if (sl.level >= 0x3c0) {
                out = 0;
            } else {
                const int att = std::min(((sl.eg == Eg::attack && eghold) ? 0 : int(sl.level)) + tl4 + tremolo(), 0x3ff);
                out = (smp * (127 - (att & 63))) >> (7 + (att >> 6));
            }
        }
        if (!stwinh) *stack_slot = std::int16_t(std::clamp<std::int32_t>(out, -32768, 32767));
        if (disdl && out) mix(out, disdl, pan, sum_l[i], sum_r[i]);
    }
    idle_run_[std::size_t(s)] = idle;
    slots_[std::size_t(s)] = sl;
    if (!lfo_live && rep_ == 1) {
        lfo_t_[std::size_t(s)] = t0;
        t_ = t0 + std::uint32_t(done);
        sync_lfo(s);
    } else if (!lfo_live && done > 0) {  // the same steps in one go (rep_ of them a sample)
        Slot& o = slots_[std::size_t(s)];
        const std::uint32_t steps = std::uint32_t(done * rep_);
        if (lfo & 0x8000) {
            o.lfo_phase = 0, o.lfo_count = 0;
        } else if (o.lfo_count >= steps) {
            o.lfo_count = std::uint16_t(o.lfo_count - steps);
        } else {
            const std::uint32_t period = P + 1, first = o.lfo_count + 1u, rem = steps - first, more = rem / period;
            o.lfo_phase = std::uint8_t(o.lfo_phase + 1 + more);
            o.lfo_count = std::uint16_t(P - rem % period);
            o.lfo_noise = std::uint8_t(lfsr[std::size_t((first + more * period - 1) / std::uint32_t(rep_))] >> 3);
        }
    }
    if (dropped) active_mask_ &= ~(1u << s), lfo_t_[std::size_t(s)] = t0 + std::uint32_t(done);
}

void Scsp::run_begin(int frames, const std::int16_t* cd, std::int16_t* out, bool silent) {
    run_.cd = cd, run_.out = out, run_.f = run_.n = run_.out_f = 0, run_.on = true, run_.silent = silent;
    run_.slot.fill(0);
    const std::size_t n = std::size_t(runs(frames));
    std::fill_n(sum_l_.data(), n, 0), std::fill_n(sum_r_.data(), n, 0);
}

void Scsp::run_to(int f) {
    if (f <= run_.f) return;
    if (!run_.silent && (effects_on_ || (fm_mask_ & active_mask_))) {  // slots that hear each other: sample by sample
        output_now();
        run_.on = false;
        for (int i = run_.f; i < f; ++i) {
            const std::int16_t cl = run_.cd[2 * i], cr = run_.cd[2 * i + 1];
            std::int32_t l = 0, r = 0, c0 = 0, c1 = 0;
            if (i % rep_ == 0) {
                render(l, r, cl, cr);
                if (rep_ > 1) render_cd_only(c0, c1, cl, cr);
                held_l_ = l - c0, held_r_ = r - c1;
            } else {
                render_cd_only(l, r, cl, cr);
                l = std::clamp<std::int32_t>(l + held_l_, -32768, 32767), r = std::clamp<std::int32_t>(r + held_r_, -32768, 32767);
            }
            run_.out[2 * i] = std::int16_t(l), run_.out[2 * i + 1] = std::int16_t(r);
        }
        run_.on = true;
        run_.f = run_.out_f = f, run_.n = runs(f), run_.slot.fill(run_.n);
        return;
    }
    const int n = run_.silent ? run_.n : runs(f);
    for (int i = run_.n; i < n; ++i, ++t_) {
        lfsr_ = (lfsr_ >> 1) | (((lfsr_ ^ (lfsr_ >> 5)) & 1) << 16);
        lfsr_seq_[std::size_t(i)] = lfsr_;
        noise_hist_[t_ & 1023] = std::uint8_t(lfsr_ >> 3);
    }
    run_.f = f, run_.n = n;
}

void Scsp::run_end() {
    output_now();
    run_.on = false;
}

void Scsp::slot_now(int s) {
    if (!run_.on) return;
    const int from = run_.slot[std::size_t(s)], n = run_.n - from;
    run_.slot[std::size_t(s)] = run_.n;
    if (n <= 0 || !(active_mask_ >> s & 1u)) return;
    // 32-bit positions hold while a loop is at least one (largest) step long and the position is about in range.
    const int oct = signed_oct(reg(s, kPitch));
    const std::int64_t most = std::int64_t((4095 << (oct + 8)) >> 4) * rep_;
    const std::int64_t len = (std::int64_t(reg(s, kLea)) - reg(s, kLsa)) << 14;
    const Slot& sl = slots_[std::size_t(s)];
    const bool narrow =
        sl.pos < 0x12000 && ((reg(s, kR0) >> 5 & 3) == 0 && !sl.backward ? true : len > 0 && len >= most);
    const std::uint32_t now = t_, t0 = now - std::uint32_t(n);
    const std::uint32_t* const lfsr = lfsr_seq_.data() + from;
    if (narrow) run_slot<false>(s, n, t0, lfsr, sum_l_.data() + from, sum_r_.data() + from);
    else run_slot<true>(s, n, t0, lfsr, sum_l_.data() + from, sum_r_.data() + from);
    t_ = now;
}

void Scsp::output_now() {
    if (!run_.on) return;
    slots_now();
    if (mpro_dirty_) mpro_dirty_ = false, dsp_.load(regs_.data());
    const int from = run_.out_f, k = runs(from);
    output(run_.f - from, sum_l_.data() + k, sum_r_.data() + k, run_.cd + 2 * from, run_.out + 2 * from, rep_, from % rep_);
    run_.out_f = run_.f;
}

// The slots' sums and the CD-DA inputs through their levels and MVOL.
void Scsp::output(int n, const std::int32_t* sum_l, const std::int32_t* sum_r, const std::int16_t* cd, std::int16_t* out,
                  int div, int phase) {
    if (n <= 0) return;
    const std::int32_t mv = kMvol[regs_[0x401] & 0x0f] * output_gain_;
    // The disc's two channels through their sends and MVOL: four gains, 2048 = 1.
    std::int32_t g[2][2] = {};
    for (int c = 0; c < 2; ++c) {
        const std::uint8_t s = regs_[std::size_t(16 + c) * 0x20 + 0x17];
        std::int32_t l = 0, r = 0;
        if (s >> 5) mix(1 << 14, s >> 5, s & 0x1f, l, r);
        g[c][0] = (l * mv) >> 14, g[c][1] = (r * mv) >> 14;
    }
    const std::int32_t gll = g[0][0], glr = g[0][1], grl = g[1][0], grr = g[1][1];
    const std::int32_t lim = mv ? (65536 * 2048) / mv : 0;  // (clamped first, the product stays in 32 bits)
    const auto voice = [mv, lim](std::int32_t v) { return ((v < -lim ? -lim : v > lim ? lim : v) * mv) >> 11; };
    const auto put = [](std::int32_t v) { return std::int16_t(v < -32768 ? -32768 : v > 32767 ? 32767 : v); };
    int k = 0;  // the next slot sum
    // At half rate a sample between two is their mean: everything comes one sample late, and nothing is held.
    std::int32_t hl = held_l_, hr = held_r_;
    for (int i = 0; i < n; ++i) {
        const std::int32_t c0 = cd[2 * i], c1 = cd[2 * i + 1];
        std::int32_t vl, vr;
        if (div == 1) {
            vl = hl = voice(sum_l[i]), vr = hr = voice(sum_r[i]);
        } else if (phase == 0) {
            const std::int32_t nl = voice(sum_l[k]), nr = voice(sum_r[k]);
            ++k, vl = (hl + nl) >> 1, vr = (hr + nr) >> 1, hl = nl, hr = nr;
        } else {
            vl = hl, vr = hr;
        }
        out[2 * i] = put(((c0 * gll + c1 * grl) >> 11) + vl), out[2 * i + 1] = put(((c0 * glr + c1 * grr) >> 11) + vr);
        if (++phase >= div) phase = 0;
    }
    held_l_ = hl, held_r_ = hr;
    for (int c = 0; c < 2; ++c) {  // EXTS, as the last sample leaves them
        const std::uint16_t v = std::uint16_t(cd[2 * (n - 1) + c]);
        regs_[0xEE0 + 2 * std::size_t(c)] = std::uint8_t(v >> 8), regs_[0xEE1 + 2 * std::size_t(c)] = std::uint8_t(v);
    }
}

void Scsp::render_cd_only(std::int32_t& left, std::int32_t& right, std::int16_t cd_left, std::int16_t cd_right) {
    std::int32_t sum_l = 0, sum_r = 0;
    const std::int16_t cd[2] = {cd_left, cd_right};
    for (int n = 0; n < 2; ++n) {
        regs_[0xEE0 + 2 * std::size_t(n)] = std::uint8_t(std::uint16_t(cd[n]) >> 8);
        regs_[0xEE1 + 2 * std::size_t(n)] = std::uint8_t(cd[n]);
        const std::uint8_t r = regs_[std::size_t(16 + n) * 0x20 + 0x17];
        if (r >> 5) mix(cd[n], r >> 5, r & 0x1f, sum_l, sum_r);
    }
    const std::int64_t mv = std::int64_t(kMvol[regs_[0x401] & 0x0f]) * output_gain_;
    left = std::int32_t(std::clamp<std::int64_t>((sum_l * mv) >> 11, -32768, 32767));
    right = std::int32_t(std::clamp<std::int64_t>((sum_r * mv) >> 11, -32768, 32767));
}

}  // namespace spe::snd
