#include <cstring>
#include "sat/machine.h"

#include <cstdio>

#include "sat/devices.h"
#include "sat/prof.h"
#include "sat/scu.h"

#ifdef __PSP__
#include <pspkernel.h>
#endif
namespace spe::sat {
std::uint64_t g_psp_snd_us = 0, g_psp_cd_us = 0;  // PSP profiling (field sound time); unused elsewhere
bool g_psp_vdp1_gpu = false;  // PSP: set by main_psp when the renderer draws VDP1 lists on the GPU
std::uint64_t g_psp_vdp1_us = 0, g_psp_copy_us = 0;  // PSP profiling: Vdp1Device::draw (incl. rasterizer), display VRAM copy

namespace {
// SH-2 vector numbers the Saturn BIOS maps SCU interrupts to.
constexpr int kVecVblankIn = 0x40;
constexpr int kVecVblankOut = 0x41;
}  // namespace

Machine* g_machine_ptr = nullptr;
Machine& machine() {
    static Machine m;
    g_machine_ptr = &m;
    return m;
}

Machine::Machine() = default;

void Machine::index_code(std::uint32_t address, const CodeEntry* e) {
    const std::size_t mask = code_index.size() - 1;
    std::size_t i = (address * 2654435761u >> 12) & mask;
    while (code_index[i].second && code_index[i].first != address) i = (i + 1) & mask;
    code_index[i] = {address, e};
}

void Machine::register_code(std::uint32_t address, Thunk fn, const char* name) {
    CodeEntry& e = code[address];
    e = {fn, name};
    if (code_index.size() < 4 * code.size() + 16) {  // (load below 1/4: short probes)
        std::size_t n = 1024;
        while (n < 8 * code.size() + 16) n <<= 1;
        code_index.assign(n, {0, nullptr});
        for (const auto& kv : code) index_code(kv.first, &kv.second);
    } else {
        index_code(address, &e);
    }
}

std::uint32_t Machine::call(std::uint32_t address, std::uint32_t r4, std::uint32_t r5, std::uint32_t r6,
                            std::uint32_t r7) {
    const CodeEntry* ce = nullptr;
    if (!code_index.empty()) {
        const std::size_t mask = code_index.size() - 1;
        for (std::size_t i = (address * 2654435761u >> 12) & mask; code_index[i].second; i = (i + 1) & mask)
            if (code_index[i].first == address) { ce = code_index[i].second; break; }
    }
    if (!ce || !ce->fn) {
        char buf[96];
        std::snprintf(buf, sizeof buf, "call to unported code at 0x%08X (field %llu)", address,
                      static_cast<unsigned long long>(field));
        fatal(buf);
    }
    recent_[recent_pos_++ & (recent_.size() - 1)] = address;  // (32 entries)
    if (__builtin_expect(trace_calls, 0))
        std::fprintf(stderr, "[%llu] call %08X %s(%X, %X, %X, %X)\n", static_cast<unsigned long long>(field), address,
                     ce->name, r4, r5, r6, r7);
    return ce->fn(r4, r5, r6, r7);
}

std::string Machine::recent_calls() const {
    std::string s;
    const std::size_t n = recent_pos_ < recent_.size() ? recent_pos_ : recent_.size();
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint32_t a = recent_[(recent_pos_ - n + i) % recent_.size()];
        char buf[64];
        const auto it = code.find(a);
        std::snprintf(buf, sizeof buf, " %08X%s%s", a, it != code.end() ? ":" : "", it != code.end() ? it->second.name : "");
        s += buf;
    }
    return s;
}

void Machine::vblank_out() {
    // The vblank-in half of the last field has run already: wait for the next one first.
    if (vblank_out_done) vblank();
    // DMA transfers armed for the event start first; masked interrupts are not delivered (SCU IMS bit 0 =
    // vblank-in, bit 1 = vblank-out).
    if (auto* scu = dynamic_cast<ScuDevice*>(mem.device_at(0x05FE0000))) scu->start_factor(1);
    if (vectors[kVecVblankOut] && !(scu_mask & 2)) call(vectors[kVecVblankOut], 0, 0, 0, 0);
    // The display starts (decision 0002, "Presentation phase"): a VDP1 frame change requested by now, the
    // vblank-out handler's FBCR write included, shows in this field's picture, over the VDP2 state as of now.
    auto* vdp1 = dynamic_cast<Vdp1Device*>(mem.device_at(0x05D00000));
    if (vdp1) vdp1->vblank();
    display.regs = mem.device_at(0x05F80000)->regs();
    bool latch = true;
    if (display_lazy && vdp1) {
        const std::uint64_t rev = vdp1->shown().revision;
        if (rev != display_rev) display_rev = rev, display_pending = true;
        latch = display_pending;
    }
#ifdef __PSP__
    const std::uint64_t t_c0 = sceKernelGetSystemTimeWide();
#endif
    if (latch) {
        if (display.vram.size() != mem.vdp2_vram.size()) {
            display.vram = mem.vdp2_vram, mem.vdp2_dirty.fill(0), ++display_gen;
            display_page.fill(display_gen);
        } else {
            bool any = false;
            std::uint32_t four;
            for (std::size_t p = 0; p < mem.vdp2_dirty.size(); ++p) {
                if (!(p & 3) && (std::memcpy(&four, &mem.vdp2_dirty[p], 4), four == 0)) { p += 3; continue; }
                if (!mem.vdp2_dirty[p]) continue;
                mem.vdp2_dirty[p] = 0;
                // Much of what is written is what was there: only a block that changed is new to the renderer.
                const auto* from = reinterpret_cast<const std::uint32_t*>(&mem.vdp2_vram[p * 1024]);
                auto* to = reinterpret_cast<std::uint32_t*>(&display.vram[p * 1024]);
                std::size_t i = 0;
                while (i < 256 && from[i] == to[i]) ++i;
                if (i == 256) continue;
                if (!any) any = true, ++display_gen;
                for (; i < 256; ++i)
                    if (from[i] != to[i]) to[i] = from[i];
                display_page[p] = display_gen;
            }
        }
        if (mem.cram_dirty || display.cram.size() != mem.vdp2_cram.size()) {
            mem.cram_dirty = false;
            if (display.cram != mem.vdp2_cram) display.cram = mem.vdp2_cram, display_cram_gen = ++display_gen;
        }
    }
#ifdef __PSP__
    g_psp_copy_us += sceKernelGetSystemTimeWide() - t_c0;
#endif
    vblank_out_done = true;
}

void Machine::vblank() {
    if (!vblank_out_done) vblank_out();
    vblank_out_done = false;
    auto* scu = dynamic_cast<ScuDevice*>(mem.device_at(0x05FE0000));
    if (scu) scu->start_factor(0);
    if (vectors[kVecVblankIn] && !(scu_mask & 1)) call(vectors[kVecVblankIn], 0, 0, 0, 0);
    ++field;
#ifdef __PSP__
    const std::uint64_t t_s0 = sceKernelGetSystemTimeWide();
#endif
    prof::Mark snd(prof::kSound);
    cd.advance_field();
    sound.service();
    sound_phase += std::uint64_t(snd::kRate) * 1001;
    sound.advance(std::uint32_t(sound_phase / 60000));
    sound_phase %= 60000;
#ifdef __PSP__
    g_psp_snd_us += sceKernelGetSystemTimeWide() - t_s0;
#endif
    snd.end();
    if (on_field) on_field(*this);
    if (stop_at_field && field >= stop_at_field) throw StopRun{};
}

}  // namespace spe::sat
