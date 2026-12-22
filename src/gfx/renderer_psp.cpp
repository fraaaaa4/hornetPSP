// PSP sceGu backend for spe::gfx (480x272 native, Saturn VDP1/VDP2 composition).
#include "gfx/renderer.h"
#include "gfx/vdp1_list.h"
#include "gfx/fade_tag.h"
#include "gfx/rotation.h"
#include "sat/machine.h"
#include "sat/prof.h"

#ifdef HORNET_PSP
#include <pspdisplay.h>
#include <pspge.h>
#include <pspgu.h>
#include <pspgum.h>
#include <pspkernel.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace spe::gfx {

namespace {

constexpr int kScreenWidth = 480;
constexpr int kScreenHeight = 272;
constexpr int kBufWidth = 512;

alignas(16) unsigned int g_display_list[65536];

constexpr unsigned int kFbSize =
    kBufWidth * kScreenHeight * 2;  // 16-bit: every colour here is RGB555, and it halves the GE's fill traffic
constexpr unsigned int kFb0Offset = 0;
constexpr unsigned int kFb1Offset = kFbSize;
constexpr unsigned int kDepthOffset = kFbSize * 2;

alignas(16) std::uint16_t g_vdp1_tex[512 * 256];

struct Vertex2D {
    float u, v;
    float x, y, z;
};

bool g_gu_initialized = false;

// --- VDP1 dots, a CPU port of src/gfx/vdp1.hlsl (same rules; the lines come from walk_vdp1_list) ---
inline std::uint32_t vr8(const std::uint8_t* v, std::uint32_t a) { return v[a & 0x7ffffu]; }
inline std::uint32_t vr16(const std::uint8_t* v, std::uint32_t a) {
    a &= 0x7fffeu;
    return (std::uint32_t(v[a]) << 8) | v[a + 1];
}

std::uint32_t texel_of(std::uint32_t i, std::uint32_t count, std::uint32_t size) {
    if (count >= size) {
        const std::uint32_t n = count - 1u;
        return n == 0u ? 0u : (2u * i * (size - 1u) + n - 1u) / (2u * n);
    }
    return ((2u * i + 1u) * size) / (2u * count);
}

bool vdp1_texel(const Vdp1Prim& p, const std::uint8_t* vram, std::uint32_t tx, std::uint32_t ty, std::uint32_t& word) {
    word = 0;
    const std::uint32_t mode = (p.pmod >> 3) & 7u;
    const bool spd = (p.pmod >> 6) & 1u, ecd = (p.pmod >> 7) & 1u;
    const std::uint32_t i = ty * p.tex_w + tx;
    bool ok = true;
    if (mode <= 1u) {
        const std::uint32_t b = vr8(vram, p.srca + i / 2u);
        const std::uint32_t dot = (i & 1u) ? (b & 15u) : (b >> 4);
        if (dot == 15u && !ecd) ok = false;
        if (dot == 0u && !spd) ok = false;
        word = mode == 0u ? ((p.colr & 0xfff0u) | dot) : vr16(vram, p.colr * 8u + dot * 2u);
    } else if (mode <= 4u) {
        const std::uint32_t dot = vr8(vram, p.srca + i);
        if (dot == 255u && !ecd) ok = false;
        if (dot == 0u && !spd) ok = false;
        const std::uint32_t mask = mode == 2u ? 0x3fu : mode == 3u ? 0x7fu : 0xffu;
        word = (p.colr & ~mask & 0xffffu) | (dot & mask);
    } else {
        const std::uint32_t c = vr16(vram, p.srca + i * 2u);
        if (c == 0x7fffu && !ecd) ok = false;
        if ((c & 0x8000u) == 0u && !spd) ok = false;
        word = c;
    }
    return ok;
}

std::uint32_t gouraud_step(std::uint32_t g0, std::uint32_t g1, int i, int n) {
    std::uint32_t g = 0;
    const std::uint32_t count = std::uint32_t(std::max(n, 0)) + 1u;
    for (std::uint32_t c = 0; c < 15u; c += 5u) {
        const std::uint32_t a = (g0 >> c) & 31u, b = (g1 >> c) & 31u;
        const std::uint32_t v = b >= a ? a + texel_of(std::uint32_t(i), count, b - a + 1u)
                                       : b + texel_of(count - 1u - std::uint32_t(i), count, a - b + 1u);
        g |= v << c;
    }
    return g;
}

// t[i] = texel_of(i, count, size) for i in [lo, hi], stepped with a running remainder.
void texel_ramp(std::uint16_t* t, std::uint32_t count, std::uint32_t size, int lo, int hi) {
    if (lo > hi) return;
    std::uint32_t den, num0, inc;
    if (count >= size) {
        const std::uint32_t n = count - 1u;
        if (n == 0u) { t[0] = 0; return; }
        den = 2u * n, num0 = n - 1u, inc = 2u * (size - 1u);
    } else {
        den = 2u * count, num0 = size, inc = 2u * size;
    }
    const std::uint32_t num = num0 + inc * std::uint32_t(lo), iq = inc / den, ir = inc % den;
    std::uint32_t q = num / den, r = num % den;
    for (int i = lo; i <= hi; ++i) {
        t[i] = std::uint16_t(q);
        q += iq, r += ir;
        if (r >= den) r -= den, ++q;
    }
}

std::uint32_t vdp1_shade(std::uint32_t word, std::uint32_t g) {
    std::uint32_t r = word & 0x8000u;
    for (std::uint32_t c = 0; c < 15u; c += 5u) {
        const int v = int((word >> c) & 31u) + int((g >> c) & 31u) - 16;
        r |= std::uint32_t(std::clamp(v, 0, 31)) << c;
    }
    return r;
}

// --- VDP2 RBG0 (Daytona's sky), a CPU port of rbg0_texel in vdp2.hlsl: drawn where the sprite layer is empty ---
// CRAM entry i (16-bit word at 2*i) as a 555 colour with bit 15 set: filled once per render, read per dot.
std::uint16_t g_cram555[2048];

struct Rbg0 {
    const std::uint8_t* regs = nullptr;
    const std::uint8_t* vram = nullptr;
    const std::uint8_t* cram = nullptr;
    bool on = false, transparent_code = true, bitmap = false, one_word = false;
    std::uint32_t colors = 0, char_size = 0, craof = 0, raplsz = 0, raovr = 0, plane_w = 512, plane_h = 512;
    std::uint32_t field_w = 2048, field_h = 2048, bmp_h = 256, bmp_base = 0, bmp_pal = 0, pncn = 0, map_hi = 0;
    std::uint32_t cram_mode = 0, param = 0;
    std::uint32_t mp[8] = {};
    std::array<RotationLine, kRotationLines> rot{};

    std::uint32_t reg(std::uint32_t off) const { return (std::uint32_t(regs[off]) << 8) | regs[off + 1]; }
    std::uint32_t v16(std::uint32_t a) const { a &= 0x7fffeu; return (std::uint32_t(vram[a]) << 8) | vram[a + 1]; }
    std::uint32_t v8(std::uint32_t a) const { return vram[a & 0x7ffffu]; }
    std::uint32_t c16(std::uint32_t a) const { a &= 0xffeu; return (std::uint32_t(cram[a]) << 8) | cram[a + 1]; }

    void setup(const Vdp2View& v) {
        regs = v.regs, vram = v.vram, cram = v.cram;
        on = false;
        if (!regs || !vram || !cram) return;
        if (!((reg(0x20) >> 4) & 1u) || (reg(0xfc) & 7u) == 0) return;  // RBG0 off / priority 0
        on = true;
        transparent_code = !((reg(0x20) >> 12) & 1u);
        const std::uint32_t chctlb = reg(0x2a);
        colors = (chctlb >> 12) & 7u, char_size = (chctlb >> 8) & 1u, bitmap = (chctlb >> 9) & 1u;
        bmp_h = ((chctlb >> 10) & 1u) ? 512u : 256u;
        craof = reg(0xe6) & 7u;
        cram_mode = (reg(0x0e) >> 12) & 3u;
        const std::uint32_t rpmd = reg(0xb0) & 3u;
        param = rpmd == 1u ? 1u : 0u;
        const std::uint32_t plsz = reg(0x3a);
        raplsz = (plsz >> (8u + param * 4u)) & 3u, raovr = (plsz >> (10u + param * 4u)) & 3u;
        plane_w = (raplsz & 1u) ? 1024u : 512u, plane_h = raplsz >= 2u ? 1024u : 512u;
        field_w = plane_w * 4u, field_h = plane_h * 4u;
        map_hi = (reg(0x3e) >> (param * 4u)) & 7u;
        bmp_base = map_hi * 0x20000u;
        bmp_pal = (reg(0x2e) & 7u) << 4;
        pncn = reg(0x38), one_word = (pncn >> 15) & 1u;
        for (int i = 0; i < 8; ++i) mp[i] = reg(0x50u + param * 0x10u + std::uint32_t(i) * 2u);
        rotation_lines(regs, vram, rot, int(param));
    }

    std::uint16_t cram555(std::uint32_t index) const {
        if (cram_mode >= 2u) {
            const std::uint32_t a = (index & 0x3ffu) * 4u, hi = c16(a), lo = c16(a + 2u);
            return std::uint16_t(((lo & 0xffu) >> 3) | (((lo >> 8) >> 3) << 5) | (((hi & 0xffu) >> 3) << 10));
        }
        return std::uint16_t(c16((index & (0x3ffu | (cram_mode << 10))) * 2u) & 0x7fffu);
    }

    bool fetch(std::uint32_t base, std::uint32_t i, std::uint32_t palette, std::uint16_t& out) const {
        if (colors <= 2u) {
            std::uint32_t dot, index;
            if (colors == 0u) {
                const std::uint32_t b = v8(base + i / 2u);
                dot = (i & 1u) ? (b & 15u) : (b >> 4);
                index = (palette << 4) | dot;
            } else if (colors == 1u) {
                dot = v8(base + i);
                index = ((palette & 0x70u) << 4) | dot;
            } else {
                dot = v16(base + i * 2u) & 0x7ffu;
                index = dot;
            }
            if (dot == 0u && transparent_code) return false;
            out = cram555((craof << 8) + index);
            return true;
        }
        if (colors == 3u) {
            const std::uint32_t c = v16(base + i * 2u);
            if (!(c & 0x8000u) && transparent_code) return false;
            out = std::uint16_t(c & 0x7fffu);
            return true;
        }
        const std::uint32_t hi = v16(base + i * 4u), lo = v16(base + i * 4u + 2u);
        if (!(hi & 0x8000u) && transparent_code) return false;
        out = std::uint16_t(((lo & 0xffu) >> 3) | (((lo >> 8) >> 3) << 5) | (((hi & 0xffu) >> 3) << 10));
        return true;
    }

    // One dot at plane field point (fx, fy): false where nothing is shown. out: RGB555.
    bool dot(int fx, int fy, std::uint16_t& out) const {
        bool outside = fx < 0 || fy < 0 || std::uint32_t(fx) >= field_w || std::uint32_t(fy) >= field_h;
        if (raovr == 3u) outside = fx < 0 || fy < 0 || fx >= 512 || fy >= 512;
        if (outside && raovr >= 2u) return false;
        const std::uint32_t px = std::uint32_t(fx) & (field_w - 1u), py = std::uint32_t(fy) & (field_h - 1u);
        if (bitmap) return fetch(bmp_base, (py % bmp_h) * 512u + (px % 512u), bmp_pal, out);

        const std::uint32_t cells_per_row = char_size ? 32u : 64u;
        const std::uint32_t word_bytes = one_word ? 2u : 4u;
        const std::uint32_t page_bytes = cells_per_row * cells_per_row * word_bytes;
        const std::uint32_t plane = (py / plane_h) * 4u + (px / plane_w);
        std::uint32_t map = (map_hi << 6) | ((mp[plane / 2u] >> ((plane & 1u) * 8u)) & 63u);
        if (raplsz & 1u) map &= ~1u;
        if (raplsz >= 2u) map &= ~2u;
        const std::uint32_t lx = px % plane_w, ly = py % plane_h;
        const std::uint32_t page = (ly / 512u) * (plane_w / 512u) + (lx / 512u);
        const std::uint32_t cell_px = char_size ? 16u : 8u;
        const std::uint32_t cx = (lx % 512u) / cell_px, cy = (ly % 512u) / cell_px;
        const std::uint32_t pn = map * page_bytes + page * page_bytes + (cy * cells_per_row + cx) * word_bytes;

        const std::uint32_t w0 = v16(pn);
        std::uint32_t palette, charnum;
        bool hf, vf;
        if (!one_word) {
            const std::uint32_t w1 = v16(pn + 2u);
            vf = (w0 >> 15) & 1u, hf = (w0 >> 14) & 1u;
            palette = w0 & 0x7fu, charnum = w1 & 0x7fffu;
        } else {
            const std::uint32_t scn = pncn & 31u;
            palette = colors == 0u ? (((w0 >> 12) & 15u) | (((pncn >> 5) & 7u) << 4)) : (((w0 >> 12) & 7u) << 4);
            if (!((pncn >> 14) & 1u)) {
                vf = (w0 >> 11) & 1u, hf = (w0 >> 10) & 1u;
                const std::uint32_t cn = w0 & 0x3ffu;
                charnum = char_size == 0u ? ((scn << 10) | cn) : (((scn >> 2) << 12) | (cn << 2) | (scn & 3u));
            } else {
                vf = hf = false;
                const std::uint32_t cn = w0 & 0xfffu;
                charnum = char_size == 0u ? (((scn >> 2) << 12) | cn) : (((scn >> 4) << 14) | (cn << 2) | (scn & 3u));
            }
        }
        std::uint32_t ix = lx % cell_px, iy = ly % cell_px;
        if (hf) ix = cell_px - 1u - ix;
        if (vf) iy = cell_px - 1u - iy;
        const std::uint32_t cell = (iy / 8u) * 2u + (ix / 8u);
        const std::uint32_t units = colors == 0u ? 1u : colors == 1u ? 2u : colors <= 3u ? 4u : 8u;
        const std::uint32_t base = ((charnum + cell * units) * 0x20u) & 0x7ffffu;
        return fetch(base, (iy % 8u) * 8u + (ix % 8u), palette, out);
    }
};

// VDP2 NBG0-3 (sky, HUD): cell layers, no zoom / line scroll / bitmap. The 2x2 plane field is tiled into the 4x4 one
// Rbg0 uses.
struct Nbg : Rbg0 {
    int prio = 0;
    std::uint32_t scx = 0, scy = 0, wctl = 0;
    int wx0[2] = {}, wy0[2] = {}, wx1[2] = {}, wy1[2] = {};

    // Window mask of one line: -1 = no window (all visible), else the number of visible dots (vis[x] = 1 where shown).
    int window_mask(int y, int w, std::uint8_t* vis) const {
        if (!(wctl & 0x0au)) return -1;
        // Same rule as vdp2.hlsl (measured on the oracle): each enabled window COVERS (hides) its inside when its area
        // bit is clear and its outside when set; covered areas are joined by OR, or by AND when bit 7 is set.
        const bool use_and = (wctl & 0x80u) != 0;
        int n = 0, bp[6], nb = 0;  // the mask only changes at the window edges: evaluate it once per segment
        bp[nb++] = 0, bp[nb++] = w;
        for (int k = 0; k < 2; ++k)
            if (wctl & (2u << (2 * k))) bp[nb++] = std::clamp(wx0[k], 0, w), bp[nb++] = std::clamp(wx1[k] + 1, 0, w);
        for (int i = 1; i < nb; ++i)
            for (int j = i; j > 0 && bp[j - 1] > bp[j]; --j) std::swap(bp[j - 1], bp[j]);
        for (int i = 0; i + 1 < nb; ++i) {
            const int x = bp[i], e = bp[i + 1];
            if (x >= e) continue;
            bool any = false, all = true, used = false;
            for (int k = 0; k < 2; ++k) {
                if (!(wctl & (2u << (2 * k)))) continue;
                const bool inside = x >= wx0[k] && x <= wx1[k] && y >= wy0[k] && y <= wy1[k];
                const bool covered = inside != bool(wctl & (1u << (2 * k)));
                any = any || covered, all = all && covered, used = true;
            }
            const bool hidden = used && (use_and ? all : any);
            std::fill(vis + x, vis + e, std::uint8_t(!hidden));
            if (!hidden) n += e - x;
        }
        return n;
    }

    void setup_nbg(const Vdp2View& v, int i) {
        regs = v.regs, vram = v.vram, cram = v.cram;
        on = false;
        if (!regs || !vram || !cram) return;
        const std::uint32_t bgon = reg(0x20);
        prio = int((reg(i < 2 ? 0xf8 : 0xfa) >> ((i & 1) * 8)) & 7u);
        if (!((bgon >> i) & 1u) || prio == 0) return;
        const std::uint32_t ch = reg(i < 2 ? 0x28 : 0x2a);
        bool bmp = false;
        if (i == 0) char_size = ch & 1u, bmp = (ch >> 1) & 1u, colors = (ch >> 4) & 7u;
        else if (i == 1) char_size = (ch >> 8) & 1u, bmp = (ch >> 9) & 1u, colors = (ch >> 12) & 3u;
        else char_size = (ch >> (i == 2 ? 0 : 4)) & 1u, colors = (ch >> (i == 2 ? 1 : 5)) & 1u;
        if (bmp) return;
        bitmap = false, raovr = 0;
        transparent_code = !((bgon >> (8 + i)) & 1u);
        craof = (reg(0xe4) >> (4 * i)) & 7u;
        cram_mode = (reg(0x0e) >> 12) & 3u;
        raplsz = (reg(0x3a) >> (2 * i)) & 3u;
        plane_w = (raplsz & 1u) ? 1024u : 512u, plane_h = raplsz >= 2u ? 1024u : 512u;
        field_w = plane_w * 4u, field_h = plane_h * 4u;
        map_hi = (reg(0x3c) >> (4 * i)) & 7u;
        pncn = reg(0x30 + 2 * i), one_word = (pncn >> 15) & 1u;
        for (int r = 0; r < 4; ++r) mp[2 * r] = mp[2 * r + 1] = reg(0x40 + 4 * i + ((r & 1) ? 2 : 0));
        static const std::uint32_t so[4] = {0x70, 0x80, 0x90, 0x94};
        wctl = (reg(i < 2 ? 0xd0 : 0xd2) >> ((i & 1) * 8)) & 0xffu;
        for (int k = 0; k < 2; ++k) {
            const std::uint32_t b = 0xc0u + 8u * std::uint32_t(k);
            const int sh = ((reg(0x00) >> 1) & 1u) ? 0 : 1;
            wx0[k] = int(reg(b) & 0x3ffu) >> sh, wy0[k] = int(reg(b + 2) & 0x3ffu);
            wx1[k] = int(reg(b + 4) & 0x3ffu) >> sh, wy1[k] = int(reg(b + 6) & 0x3ffu);
        }
        scx = reg(so[i]) & 0x7ffu, scy = reg(so[i] + (i < 2 ? 4u : 2u)) & 0x7ffu;
        on = true;
    }

    // One screen line: RGB555 | 0x8000, or 0 where transparent. Works a cell run (up to 8 dots) at a time.
    void line(int y, int w, std::uint16_t* out, int xs = 0) const {  // dots xs..w-1 only (out is indexed by screen x)
        const std::uint32_t py = (scy + std::uint32_t(y)) & (field_h - 1u);
        const std::uint32_t cpx = char_size ? 16u : 8u, cpr = char_size ? 32u : 64u, wb = one_word ? 2u : 4u;
        const std::uint32_t page_bytes = cpr * cpr * wb;
        const std::uint32_t units = colors == 0u ? 1u : colors == 1u ? 2u : colors <= 3u ? 4u : 8u;
        const std::uint32_t cs = char_size ? 4u : 3u, pws = plane_w == 1024u ? 10u : 9u,
                            phs = plane_h == 1024u ? 10u : 9u;  // all powers of two
        const std::uint32_t ly = py & (plane_h - 1u), cy = (ly & 511u) >> cs;
        for (int x = xs; x < w;) {
            const std::uint32_t px = (scx + std::uint32_t(x)) & (field_w - 1u), lx = px & (plane_w - 1u);
            const std::uint32_t plane = (py >> phs) * 4u + (px >> pws);
            std::uint32_t map = (map_hi << 6) | ((mp[plane / 2u] >> ((plane & 1u) * 8u)) & 63u);
            if (raplsz & 1u) map &= ~1u;
            if (raplsz >= 2u) map &= ~2u;
            const std::uint32_t page = (ly / 512u) * (plane_w / 512u) + (lx / 512u);
            const std::uint32_t pn = (map + page) * page_bytes + (cy * cpr + ((lx & 511u) >> cs)) * wb;
            const std::uint32_t w0 = v16(pn);
            std::uint32_t palette, charnum;
            bool hf, vf;
            if (!one_word) {
                vf = (w0 >> 15) & 1u, hf = (w0 >> 14) & 1u;
                palette = w0 & 0x7fu, charnum = v16(pn + 2u) & 0x7fffu;
            } else {
                const std::uint32_t scn = pncn & 31u;
                palette = colors == 0u ? (((w0 >> 12) & 15u) | (((pncn >> 5) & 7u) << 4)) : (((w0 >> 12) & 7u) << 4);
                if (!((pncn >> 14) & 1u)) {
                    vf = (w0 >> 11) & 1u, hf = (w0 >> 10) & 1u;
                    const std::uint32_t cn = w0 & 0x3ffu;
                    charnum = char_size == 0u ? ((scn << 10) | cn) : (((scn >> 2) << 12) | (cn << 2) | (scn & 3u));
                } else {
                    vf = hf = false;
                    const std::uint32_t cn = w0 & 0xfffu;
                    charnum =
                        char_size == 0u ? (((scn >> 2) << 12) | cn) : (((scn >> 4) << 14) | (cn << 2) | (scn & 3u));
                }
            }
            const std::uint32_t ix = lx & (cpx - 1u);
            std::uint32_t iy = ly & (cpx - 1u);
            if (vf) iy = cpx - 1u - iy;
            const std::uint32_t run = std::min<std::uint32_t>(8u - (ix & 7u), std::uint32_t(w - x));
            const std::uint32_t jx0 = hf ? cpx - 1u - ix : ix;
            const std::uint32_t cell = (iy / 8u) * 2u + jx0 / 8u;
            const std::uint32_t base = ((charnum + cell * units) * 0x20u) & 0x7ffffu;
            if (transparent_code && colors <= 1u) {  // blank row of the cell: skip its dots
                const std::uint32_t rb = colors == 0u ? 4u : 8u;
                std::uint32_t any = 0;
                for (std::uint32_t j = 0; j < rb; ++j) any |= v8(base + (iy % 8u) * rb + j);
                if (!any) {
                    std::fill(out + x, out + x + run, std::uint16_t(0));
                    x += int(run);
                    continue;
                }
            }
            if (colors <= 1u &&
                cram_mode < 2u) {  // 4/8-bit dots, plain CRAM: the generic fetch() without its per-dot branches
                const std::uint32_t cmask = 0x3ffu | (cram_mode << 10);
                const std::uint32_t pal = colors == 0u ? (palette << 4) : ((palette & 0x70u) << 4);
                const std::uint32_t rbase = base + (iy % 8u) * (colors == 0u ? 4u : 8u);
                for (std::uint32_t k = 0; k < run; ++k) {
                    const std::uint32_t idx = (hf ? jx0 - k : jx0 + k) & 7u;
                    std::uint32_t dot;
                    if (colors == 0u) {
                        const std::uint32_t bb = v8(rbase + (idx >> 1));
                        dot = (idx & 1u) ? (bb & 15u) : (bb >> 4);
                    } else {
                        dot = v8(rbase + idx);
                    }
                    out[x + int(k)] = (dot == 0u && transparent_code) ? std::uint16_t(0)
                                                                      : g_cram555[((craof << 8) + (pal | dot)) & cmask];
                }
                x += int(run);
                continue;
            }
            for (std::uint32_t k = 0; k < run; ++k) {
                const std::uint32_t jx = hf ? jx0 - k : jx0 + k;
                std::uint16_t c = 0;
                out[x + int(k)] =
                    fetch(base, (iy % 8u) * 8u + (jx % 8u), palette, c) ? std::uint16_t(c | 0x8000u) : std::uint16_t(0);
            }
            x += int(run);
        }
    }
};

Rbg0 g_rbg0;
Nbg g_nbg[4];
constexpr bool kNbgOverSprite = true;   // true: draw NBG layers whose priority is above the sprite layer (HUD?)
int g_dbg_empty = 0, g_dbg_rbg = 0;
static std::uint64_t g_v1_wait_us = 0, g_v1_tex_us = 0, g_v1_build_us = 0;
static unsigned g_v1_ntex = 0, g_v1_ncmd = 0;
std::uint64_t g_walk_us = 0, g_loop_us = 0, g_chunks = 0, g_prof_us[8] = {};
unsigned g_prof_dots[8] = {}, g_prof_lines[8] = {};
constexpr bool kProfile = false;  // per-category raster timing (costs ~15% itself)
struct ProfLine {  // times one line; cat: 1 gouraud 2 mesh 3 userclip 4 4bit 5 16bit 6 8bit 7 flat
    int cat;
    unsigned dots;
    std::uint64_t t0 = kProfile ? sceKernelGetSystemTimeWide() : 0;
    ~ProfLine() {
        if (!kProfile) return;
        g_prof_us[cat] += sceKernelGetSystemTimeWide() - t0, g_prof_dots[cat] += dots, ++g_prof_lines[cat];
    }
};
struct ProfLoop {
    std::uint64_t t0 = kProfile ? sceKernelGetSystemTimeWide() : 0;
    ~ProfLoop() { if (!kProfile) return; g_loop_us += sceKernelGetSystemTimeWide() - t0; }
};
unsigned g_dots = 0, g_lines = 0, g_rects = 0;

}  // namespace

void psp_debug_counts(int& empty, int& rbg, bool& on) { empty = g_dbg_empty, rbg = g_dbg_rbg, on = g_rbg0.on; }

void psp_raster_stats(unsigned& walk_us, unsigned& dots, unsigned& lines, unsigned& rects) {
    walk_us = unsigned(g_walk_us), dots = g_dots, lines = g_lines, rects = g_rects;
    g_walk_us = 0, g_dots = g_lines = g_rects = 0;
}

void psp_raster_profile(char* out, std::size_t n) {
    static const char* names[8] = {"?", "gouraud", "mesh", "uclip", "4bit", "16bit", "8bit", "flat"};
    int len = std::snprintf(out, n, "loop=%u chunks=%u", unsigned(g_loop_us), unsigned(g_chunks));
    for (int i = 1; i < 8 && len > 0 && std::size_t(len) < n; ++i)
        len += std::snprintf(out + len, n - std::size_t(len), " | %s us=%u dots=%u lines=%u", names[i],
                             unsigned(g_prof_us[i]), g_prof_dots[i], g_prof_lines[i]);
    if (len > 0 && std::size_t(len) < n)
        len += std::snprintf(out + len, n - std::size_t(len), " || v1 per120: wait=%u tex=%u (n=%u) build=%u",
                             unsigned(g_v1_wait_us), unsigned(g_v1_tex_us), g_v1_ntex, unsigned(g_v1_build_us));
    g_v1_wait_us = g_v1_tex_us = g_v1_build_us = 0, g_v1_ntex = 0;
    g_loop_us = g_chunks = 0;
    for (int i = 0; i < 8; ++i) g_prof_us[i] = 0, g_prof_dots[i] = g_prof_lines[i] = 0;
}

const char* psp_gfx_build() {
#ifdef __OPTIMIZE__
    return "gfx: optimized";
#else
    return "gfx: NOT OPTIMIZED (-O0)";
#endif
}

void psp_init() {
    if (g_gu_initialized) return;

    sceGuInit();
    sceGuStart(GU_DIRECT, g_display_list);
    sceGuDrawBuffer(GU_PSM_5650, reinterpret_cast<void*>(kFb0Offset), kBufWidth);
    sceGuDispBuffer(kScreenWidth, kScreenHeight, reinterpret_cast<void*>(kFb1Offset), kBufWidth);
    sceGuDepthBuffer(reinterpret_cast<void*>(kDepthOffset), kBufWidth);

    sceGuOffset(2048 - (kScreenWidth / 2), 2048 - (kScreenHeight / 2));
    sceGuViewport(2048, 2048, kScreenWidth, kScreenHeight);
    sceGuDepthRange(65535, 0);
    sceGuScissor(0, 0, kScreenWidth, kScreenHeight);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuDepthFunc(GU_GEQUAL);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuFrontFace(GU_CW);
    sceGuShadeModel(GU_FLAT);
    sceGuDisable(GU_CULL_FACE);
    sceGuEnable(GU_TEXTURE_2D);
    sceGuFinish();
    sceGuSync(0, 0);

    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);
    g_gu_initialized = true;
}

std::uint64_t g_prof_ge_wait_us = 0;
static bool g_gu_pending = false;  // a finished display list is still running on the GE; its swap is owed

static bool g_gu_drawing = false;       // the GE may still read this frame's list, vertices and textures
void (*g_overlay)(std::uint32_t fb) = nullptr;  // the host's text over the finished frame (its VRAM offset)
static std::uint32_t g_draw_fb = kFb0Offset;

// Waits for the GE only: before the CPU rewrites anything it reads. The frame stays to be shown.
static void psp_sync() {
    if (!g_gu_drawing) return;
    prof::Mark mark(prof::kGeWait);
    const std::uint64_t t0 = sceKernelGetSystemTimeWide();
    sceGuSync(0, 0);
    g_prof_ge_wait_us += sceKernelGetSystemTimeWide() - t0;
    g_gu_drawing = false;
}

// Shows the frame the GE drew. The host calls it at the paced start of a field, in the vertical blank when the machine
// is on time (main_psp.cpp); a new frame's drawing calls it too, as the buffer it draws into must be the hidden one.
void psp_present() {
    if (!g_gu_pending) return;
    psp_sync();
    if (g_overlay) g_overlay(g_draw_fb);
    sceGuSwapBuffers();
    g_draw_fb = g_draw_fb == kFb0Offset ? kFb1Offset : kFb0Offset;
    g_gu_pending = false;
}

void psp_shutdown() {
    if (!g_gu_initialized) return;
    psp_present();
    sceGuTerm();
    g_gu_initialized = false;
}

std::uint64_t g_prof_nbg_us = 0, g_prof_comp_us = 0, g_prof_gu_us = 0;

// NBG line cache: a layer whose registers, scroll and CRAM are unchanged reuses its rows for kNbgReuse more renders
// (VRAM edits of a layer with unchanged registers, e.g. HUD digits, show up at most that many renders late).
constexpr int kNbgReuse = 3;
// Adaptive reuse: when an age-expiry recompute finds the layer unchanged, the next expiry is further away (staggered
// per layer so the four recomputes do not land in the same render); any change (or a signature change) brings it back
// to kNbgReuse.
constexpr int kNbgReuseMax = 15;
constexpr bool kGpuComp =
    true;  // VDP2 layers + sprite layer composed by the GPU (draw order = priority); false: the CPU loop
alignas(16) static std::uint16_t g_lcache[4][256 * 512];
static std::uint8_t g_lvalid[4][256];
static std::uint32_t g_lsig[4];
static int g_lage[4];
static int g_lscx[4], g_lscy[4];  // scroll of the cached rows
static int g_lreuse[4] = {kNbgReuse, kNbgReuse, kNbgReuse, kNbgReuse};
static bool g_lchk[4], g_lchg[4];  // age-expiry recompute in progress: did any row differ from the cached one?
static bool g_ltriv[4];           // no window hides anything of the layer: its rows can be shifted
// per-layer cache diagnostics (reset every report): renders, invalidations by reason, rows computed / shifted, time
struct NbgDiag {
    unsigned renders = 0, inv_sig = 0, inv_age = 0, inv_scroll = 0, inv_nontriv = 0, shifts = 0;
    unsigned rows_full = 0, rows_edge = 0;
    std::uint64_t full_us = 0, shift_us = 0;
    unsigned gpu_r = 0, gpu_cells = 0, gpu_conv = 0, gpu_batches = 0,
             gpu_fail = 0;     // GPU path: renders, cells drawn, cells reconverted, batches
    std::uint64_t gpu_us = 0;  // GPU path: build time (scan + convert + vertices)
};
static NbgDiag g_ndiag[4];

void psp_nbg_report(char* out, std::size_t n) {  // one line per layer, then reset
    int len = 0;
    out[0] = 0;
    for (int k = 0; k < 4 && len >= 0 && std::size_t(len) < n; ++k) {
        const NbgDiag& d = g_ndiag[k];
        len += std::snprintf(out + len, n - std::size_t(len),
                             "%snbg%d r=%u inv[sig=%u age=%u scr=%u win=%u] shift=%u rows[full=%u edge=%u] us[full=%u "
                             "shift=%u] gpu[r=%u cells=%u conv=%u batches=%u fail=%u us=%u]",
                             k ? " | " : "", k, d.renders, d.inv_sig, d.inv_age, d.inv_scroll, d.inv_nontriv, d.shifts,
                             d.rows_full, d.rows_edge, unsigned(d.full_us), unsigned(d.shift_us), d.gpu_r, d.gpu_cells,
                             d.gpu_conv, d.gpu_batches, d.gpu_fail, unsigned(d.gpu_us));
        g_ndiag[k] = NbgDiag();
    }
}

static std::uint64_t g_pg0 = 0;

// ---- VDP1 on the GPU: the walked lines become triangle strips (one strip per command), drawn between the layers under
// and over the sprite ---- Built when the list runs (psp_rasterize_vdp1), drawn at render time (psp_render_frame).
// Approximations: no mesh / gouraud / shadow / half-transparency / user clip "outside" / frame persistence; edges are
// the GPU's (not the VDP1's dot walk); coordinates scaled to the screen.
constexpr bool kGpuVdp1 = kGpuComp && true;
// A command as the chip will draw it. Its corners lie in g_v1v, as many words each as it needs: texture place (2) if
// textured, colour (1) if it fades, place on the screen (3).
struct V1Cmd {
    std::uint8_t kind;    // 0 textured, 1 flat, 2 the frame's first fill
    std::uint8_t lines;   // GU_LINES
    std::uint8_t fade;    // blended by its corners' opacity
    std::uint8_t words;   // a corner's
    std::uint16_t clip;   // index into g_v1clips
    std::uint16_t count;
    std::uint32_t first;  // word of g_v1v
    std::uint16_t tex;    // index into g_v1uses (textured)
    std::uint16_t flat;   // flat colour: the raw VDP1 word
};
struct V1Use {  // a texture with its palette, as this list uses it
    std::uint8_t fmt = 0;  // 0 T4, 1 T8, 2 5551
    const void* tex = nullptr;
    std::uint16_t* clut = nullptr;
    std::uint16_t tw = 0, th = 0, stride = 0;  // width (= row stride, power of two), height (power of two)
    std::uint16_t clut_n = 0;
};
struct V1Clip { int c[4]; };  // dots, inclusive
struct V1Tex {
    void* ptr;
    int tw, th, stride;
};
constexpr std::size_t kV1Words = 320u << 10, kV1Arena = 2u << 20;
alignas(64) static std::uint32_t g_v1v[kV1Words];
static std::vector<V1Clip> g_v1clips;
static std::vector<V1Use> g_v1uses;
constexpr int kV1Cmds = 4096;
static V1Cmd g_v1cmds[kV1Cmds];
static int g_v1ncmds = 0;
// How the corners were brought to the screen when the list was built (the display's size and the lines left out, as
// last drawn).
static float g_v1_fx = 480.0f / 352.0f, g_v1_fy = 272.0f / 224.0f, g_v1_top = 0.0f;
alignas(64) static std::uint8_t g_v1arena[kV1Arena];  // converted textures, kept while their VRAM is unwritten
constexpr std::size_t kV1Frame = 512u << 10;
alignas(64) static std::uint8_t g_v1frame[kV1Frame];  // this list's CLUTs, and the textures that cannot be kept
static bool g_v1_flush = false;                       // the kept arena or table is full: start over at the next list
static struct {
    std::vector<std::pair<std::uint16_t*, int>>
        regions;  // raw VDP1 words that still go through CRAM (CLUTs, 16-bit texels)
    std::size_t nw = 0, used = 0, frame_used = 0;
    std::uint16_t erase = 0;
    bool valid = false, ready = false;  // ready: converted, scaled and written back
} g_v1;

// Per-frame lookup tables (open addressing, emptied by bumping the generation: no clear, no node allocations).
struct V1Slot {
    std::uint64_t key;
    std::uint32_t gen;
    std::uint32_t epoch;
    V1Tex t;
    std::uint16_t* clut;
    std::uint32_t pass;
};
constexpr std::uint32_t kV1Slots = 4096;  // a frame has a few hundred distinct textures
static V1Slot g_tslots[kV1Slots], g_cslots[kV1Slots];
static std::uint32_t g_tgen = 1, g_cgen = 1, g_tcount = 0, g_ccount = 0;
static V1Slot* v1_slot(V1Slot* tab, std::uint32_t gen, std::uint64_t key, bool& found, std::uint32_t& count) {
    std::uint32_t i = std::uint32_t((key * 0x9E3779B97F4A7C15ull) >> 52) & (kV1Slots - 1);
    for (std::uint32_t n = 0; n < kV1Slots; ++n, i = (i + 1) & (kV1Slots - 1)) {
        V1Slot& sl = tab[i];
        if (sl.gen != gen) {
            if (count >= kV1Slots * 3 / 4) return nullptr;
            found = false, sl.gen = gen, sl.key = key, ++count;
            return &sl;
        }
        if (sl.key == key) { found = true; return &sl; }
    }
    return nullptr;
}

static int v1_pow2(int v, int lo) {
    int p = lo;
    while (p < v) p <<= 1;
    return p;
}
static void* v1_alloc(std::size_t bytes) {  // for this list only
    const std::size_t at = (g_v1.frame_used + 63u) & ~std::size_t(63);
    if (at + bytes > kV1Frame) return nullptr;
    g_v1.frame_used = at + bytes;
    return g_v1frame + at;
}
static void* v1_alloc_kept(std::size_t bytes) {  // (whole cache lines: each texture is written back on its own)
    const std::size_t at = (g_v1.used + 63u) & ~std::size_t(63);
    if (at + bytes > kV1Arena) return nullptr;
    g_v1.used = at + bytes;
    return g_v1arena + at;
}
// Written since the conversion in `epoch`? (sat::Memory::vdp1_written)
static bool v1_stale(std::uint32_t srca, std::uint32_t bytes, std::uint32_t epoch) {
    const auto& w = sat::g_mem_instance->vdp1_written;
    if (!bytes) return false;
    for (std::uint32_t b = srca >> 10; b <= (srca + bytes - 1) >> 10; ++b)
        if (w[b & 511u] >= epoch) return true;
    return false;
}
// 16-bit texels: words that need CRAM (not RGB) change with the palette, so such a texture is not kept.
static bool v1_all_rgb(const std::uint16_t* w, int n) {
    for (int i = 0; i < n; ++i)
        if (w[i] && !(w[i] & 0x8000u)) return false;
    return true;
}

static bool v1_texture_impl(const Vdp1Prim& p, const std::uint8_t* vram, V1Use& c) {
    const std::uint32_t mode = (p.pmod >> 3) & 7u;
    const bool spd = (p.pmod >> 6) & 1u, ecd = (p.pmod >> 7) & 1u;
    const int tw = int(p.tex_w), th = int(p.tex_h);
    const int fmt = mode <= 1u ? 0 : mode <= 4u ? 1 : 2;
    const std::uint64_t tkey = (std::uint64_t(p.srca) << 32) | (std::uint64_t(tw) << 20) | (std::uint64_t(th) << 8) |
                               std::uint64_t(fmt) |
                               (fmt == 2 ? (std::uint64_t(spd) << 4 | std::uint64_t(ecd) << 5) : 0u);
    bool tfound = false;
    V1Slot* const tsl = v1_slot(g_tslots, g_tgen, tkey, tfound, g_tcount);
    if (!tsl) return g_v1_flush = true, false;
    const std::uint32_t now = sat::g_mem_instance->vdp1_epoch;
    const std::uint32_t src_n = std::uint32_t(tw * th) * (fmt == 2 ? 2u : 1u) / (fmt == 0 ? 2u : 1u);
    if (!tfound) tsl->t = V1Tex{}, tsl->epoch = 0;
    if (!(tfound && tsl->pass == now) && (tsl->epoch == 0 || v1_stale(p.srca, src_n, tsl->epoch))) {
        V1Tex t{};
        const int hp = v1_pow2(th, 8);
        t.th = hp, t.tw = t.stride = v1_pow2(tw, fmt == 0 ? 32 : fmt == 1 ? 16 : 8);
        const std::size_t bytes = fmt == 0   ? std::size_t(t.stride / 2) * hp
                                  : fmt == 1 ? std::size_t(t.stride) * hp
                                             : std::size_t(t.stride) * hp * 2u;
        // The slot's own kept block again when it has one (one key, one size), else a new one, else this list's arena.
        const auto kept = [](const void* q) {
            return q >= static_cast<const void*>(g_v1arena) && q < static_cast<const void*>(g_v1arena + kV1Arena);
        };
        t.ptr = kept(tsl->t.ptr) ? tsl->t.ptr : v1_alloc_kept(bytes);
        if (!t.ptr) g_v1_flush = true, t.ptr = v1_alloc(bytes);
        bool keep = kept(t.ptr);
        if (t.ptr) {
            auto* d = static_cast<std::uint8_t*>(t.ptr);
            const std::size_t src_bytes = fmt == 0   ? std::size_t(tw / 2) * std::size_t(th)
                                          : fmt == 1 ? std::size_t(tw) * std::size_t(th)
                                                     : std::size_t(tw) * std::size_t(th) * 2u;
            const std::uint32_t sa = p.srca & 0x7ffffu;
            const bool fast =
                sa + src_bytes <= 0x80000u && (fmt != 2 || !(sa & 1u));  // no wrap of the 512 KB VRAM: plain pointers
            const std::uint8_t* const sp = vram + sa;
            if (fast && fmt == 0) {  // four bytes at a time
                const int nb = tw / 2;
                for (int r = 0; r < th; ++r) {
                    const std::uint8_t* sr = sp + r * nb;
                    std::uint8_t* dr = d + r * (t.stride / 2);
                    int j = 0;
                    for (; j + 4 <= nb; j += 4) {
                        std::uint32_t x;
                        std::memcpy(&x, sr + j, 4);
                        x = ((x >> 4) & 0x0f0f0f0fu) | ((x << 4) & 0xf0f0f0f0u);
                        std::memcpy(dr + j, &x, 4);
                    }
                    for (; j < nb; ++j) dr[j] = std::uint8_t((sr[j] >> 4) | (sr[j] << 4));
                }
            } else if (fast && fmt == 1) {
                for (int r = 0; r < th; ++r) std::memcpy(d + r * t.stride, sp + r * tw, std::size_t(tw));
            } else if (fast) {  // 16-bit: big endian words
                auto* w = static_cast<std::uint16_t*>(t.ptr);
                std::memset(w, 0, bytes);
                for (int r = 0; r < th; ++r) {
                    const std::uint8_t* sr = sp + r * tw * 2;
                    std::uint16_t* dr = w + r * t.stride;
                    for (int j = 0; j < tw; ++j) {
                        const std::uint32_t v = (std::uint32_t(sr[2 * j]) << 8) | sr[2 * j + 1];
                        const bool ok = !((v == 0x7fffu && !ecd) || ((v & 0x8000u) == 0u && !spd));
                        dr[j] = ok ? std::uint16_t(v) : std::uint16_t(0);
                    }
                }
                if (!v1_all_rgb(w, th * t.stride)) keep = false, g_v1.regions.emplace_back(w, th * t.stride);
            } else if (fmt == 0) {  // Saturn: high nibble first; the GE: low nibble first
                for (int r = 0; r < th; ++r)
                    for (int j = 0; j < tw / 2; ++j) {
                        const std::uint32_t b = vr8(vram, p.srca + std::uint32_t(r * (tw / 2) + j));
                        d[r * (t.stride / 2) + j] = std::uint8_t((b >> 4) | (b << 4));
                    }
            } else if (fmt == 1) {
                for (int r = 0; r < th; ++r)
                    for (int j = 0; j < tw; ++j)
                        d[r * t.stride + j] = std::uint8_t(vr8(vram, p.srca + std::uint32_t(r * tw + j)));
            } else {
                auto* w = static_cast<std::uint16_t*>(t.ptr);
                std::memset(w, 0, bytes);
                for (int r = 0; r < th; ++r)
                    for (int j = 0; j < tw; ++j) {
                        const std::uint32_t v = vr16(vram, p.srca + std::uint32_t(r * tw + j) * 2u);
                        const bool ok = !((v == 0x7fffu && !ecd) || ((v & 0x8000u) == 0u && !spd));
                        w[r * t.stride + j] = ok ? std::uint16_t(v) : std::uint16_t(0);
                    }
                if (!v1_all_rgb(w, th * t.stride)) keep = false, g_v1.regions.emplace_back(w, th * t.stride);
            }
        }
        if (t.ptr && kept(t.ptr) && keep) sceKernelDcacheWritebackRange(t.ptr, unsigned(bytes));  // (the rest: v1_draw)
        tsl->t = t, tsl->epoch = keep ? now : 0;  // (0: converted again at the next list)
        tsl->pass = now;
    }
    if (!tsl->t.ptr) return false;
    c.tex = tsl->t.ptr, c.tw = tsl->t.tw, c.th = tsl->t.th, c.stride = tsl->t.stride, c.fmt = std::uint8_t(fmt);
    if (fmt == 2) return true;
    const int n = fmt == 0 ? 16 : 256;
    const std::uint64_t ckey =
        (std::uint64_t(p.colr) << 8) | (mode << 2) | (std::uint64_t(spd) << 1) | std::uint64_t(ecd);
    bool cfound = false;
    V1Slot* const csl = v1_slot(g_cslots, g_cgen, ckey, cfound, g_ccount);
    if (!csl) return false;
    if (!cfound) {
        auto* e = static_cast<std::uint16_t*>(v1_alloc(std::size_t(n) * 2u));
        if (e) {
            const std::uint32_t mask = mode == 2u ? 0x3fu : mode == 3u ? 0x7fu : 0xffu;
            for (int d = 0; d < n; ++d) {
                std::uint32_t w;
                if (fmt == 0)
                    w = mode == 0u ? ((p.colr & 0xfff0u) | std::uint32_t(d))
                                   : vr16(vram, p.colr * 8u + std::uint32_t(d) * 2u);
                else w = (p.colr & ~mask & 0xffffu) | (std::uint32_t(d) & mask);
                const bool hide = (d == 0 && !spd) || (d == n - 1 && !ecd);
                e[d] = hide ? std::uint16_t(0) : std::uint16_t(w);
            }
            g_v1.regions.emplace_back(e, n);
        }
        csl->clut = e;
    }
    if (!csl->clut) return false;
    c.clut = csl->clut, c.clut_n = n;
    return true;
}

// The texture and palette of a command. Neighbours in the list mostly share them: the last ones by their words, before
// the tables.
struct V1Memo {
    std::uint32_t a, b, pass;
    int use;
};
static V1Memo g_v1memo[256];
static int v1_texture(std::uint32_t pmod, std::uint32_t colr, std::uint32_t srca, std::uint32_t size,
                      const std::uint8_t* vram) {  // -1: none
    const std::uint32_t a = srca | size << 16, b = colr | (pmod & 0xf8u) << 16;
    V1Memo& m = g_v1memo[(srca ^ srca >> 7 ^ colr >> 4 ^ size) & 255u];
    if (m.pass == g_cgen && m.a == a && m.b == b) return m.use;
    ++g_v1_ntex;
    Vdp1Prim p{};
    p.pmod = pmod, p.colr = colr, p.srca = srca * 8u, p.tex_w = ((size >> 8) & 0x3fu) * 8u, p.tex_h = size & 0xffu;
    V1Use t;
    const bool ok = p.tex_w && p.tex_h && v1_texture_impl(p, vram, t);
    m.a = a, m.b = b, m.pass = g_cgen, m.use = ok ? int(g_v1uses.size()) : -1;
    if (ok) g_v1uses.push_back(t);
    return m.use;
}

// Two big-endian words of a command at once: the lower half is the first.
static inline std::uint32_t v1_pair(const std::uint8_t* p) {
    std::uint32_t w;
    std::memcpy(&w, __builtin_assume_aligned(p, 4), 4);
#ifdef __mips__
    __asm__("wsbh %0, %0" : "+r"(w));
    return w;
#else
    return ((w & 0x00ff00ffu) << 8) | ((w >> 8) & 0x00ff00ffu);
#endif
}
static inline int v1_abs(int v) { return v < 0 ? -v : v; }

// A quad A B C D of the list: the VDP1 draws lines from its left edge A-D to its right edge B-C. As a strip of slices
// between the two: as many as keep every dot of the texture within half a dot of its place (a parallelogram needs one).
struct V1Pen {  // what every command needs, close together
    std::uint32_t* w;         // the next corner's words
    float fx, fy, oy;         // dots to the screen's
    int clip[2][4], at[2];    // the clips now, by "inside the user's", and their places in g_v1clips (-1: to be made)
};
static void v1_quad(V1Pen& pen, V1Cmd& c, const int (&q)[8], unsigned flip, int tex_w, int tex_h, std::uint32_t fade) {
    const int ex = (q[2] - q[0]) - (q[4] - q[6]), ey = (q[3] - q[1]) - (q[5] - q[7]);
    const int dev = std::max(v1_abs(ex), v1_abs(ey));
    const int steps = std::max(std::max(v1_abs(q[6] - q[0]), v1_abs(q[7] - q[1])),
                               std::max(v1_abs(q[4] - q[2]), v1_abs(q[5] - q[3])));
    int S = steps == 0 ? 0 : dev <= 2 ? 1 : std::min((dev + 1) / 2, steps <= 2 ? steps : std::clamp(steps / 3, 2, 12));
    static constexpr float kInv[13] = {0,        1,        1.0f / 2, 1.0f / 3,  1.0f / 4,  1.0f / 5, 1.0f / 6,
                                       1.0f / 7, 1.0f / 8, 1.0f / 9, 1.0f / 10, 1.0f / 11, 1.0f / 12};
    const float inv = kInv[S], fx = pen.fx, fy = pen.fy, oy = pen.oy;
    float lx = (float(q[0]) + 0.5f) * fx, ly = (float(q[1]) + oy) * fy, rx = (float(q[2]) + 0.5f) * fx,
          ry = (float(q[3]) + oy) * fy;
    const float ix = fx * inv, iy = fy * inv;
    const float dlx = float(q[6] - q[0]) * ix, dly = float(q[7] - q[1]) * iy, drx = float(q[4] - q[2]) * ix,
                dry = float(q[5] - q[3]) * iy;
    float ul = 0, ur = 0, v = 0, dul = 0, dur = 0, dv = 0;
    if (c.kind == 0) {  // half a texel's share of a dot in from the edges, at the first and the last line
        const float n0 = float(std::max(v1_abs(q[2] - q[0]), v1_abs(q[3] - q[1])) + 1),
                    n1 = float(std::max(v1_abs(q[4] - q[6]), v1_abs(q[5] - q[7])) + 1), ns = float(steps + 1);
        const float n01 = n0 * n1, r = 1.0f / (n01 * ns), tw = float(tex_w),
                    th = float(tex_h);  // (one division for the three)
        const float h = 0.5f * tw * r * ns, h0 = h * n1, h1 = h * n0, hv = 0.5f * th * r * n01;
        ul = h0, ur = tw - h0, dul = (h1 - h0) * inv, dur = -dul;
        if (flip & 1u) std::swap(ul, ur), std::swap(dul, dur);
        v = hv, dv = (th - hv - hv) * inv;
        if (flip & 2u) v = th - v, dv = -dv;
    }
    std::uint32_t* w = pen.w;
    const auto put = [&w](float f) { std::memcpy(w++, &f, 4); };
    c.first = std::uint32_t(w - g_v1v), c.fade = fade != 0, c.count = std::uint16_t(S == 0 ? 2 : 2 * S + 2),
    c.lines = S == 0, c.words = std::uint8_t((c.kind == 0 ? 2 : 0) + (fade ? 1 : 0) + 3);
    if (!fade) {
        if (c.kind == 0) for (int k = S; k >= 0; --k) {
            put(ul), put(v), put(lx), put(ly), put(0.0f), put(ur), put(v), put(rx), put(ry), put(0.0f);
            ul += dul, ur += dur, v += dv, lx += dlx, ly += dly, rx += drx, ry += dry;
        } else for (int k = S; k >= 0; --k) {
            put(lx), put(ly), put(0.0f), put(rx), put(ry), put(0.0f);
            lx += dlx, ly += dly, rx += drx, ry += dry;
        }
    } else {
        const std::uint32_t col = c.kind == 0 ? 0xffffffu : 0;  // (a flat one's colour: when it is drawn)
        const float fa = float((fade >> 15) & 31u) * (255.0f / 31.0f),
                    fb = float((fade >> 10) & 31u) * (255.0f / 31.0f);
        const float da = (float((fade >> 0) & 31u) * (255.0f / 31.0f) - fa) * inv,
                    db = (float((fade >> 5) & 31u) * (255.0f / 31.0f) - fb) * inv;
        for (int k = 0; k <= S; ++k) {
            const std::uint32_t cl = std::uint32_t(fa + da * float(k) + 0.01f) << 24 | col,
                                cr = std::uint32_t(fb + db * float(k) + 0.01f) << 24 | col;
            if (c.kind == 0) put(ul), put(v);
            *w++ = cl, put(lx), put(ly), put(0.0f);
            if (c.kind == 0) put(ur), put(v);
            *w++ = cr, put(rx), put(ry), put(0.0f);
            ul += dul, ur += dur, v += dv, lx += dlx, ly += dly, rx += drx, ry += dry;
        }
    }
    pen.w = w;
}

// The command list, walked as gfx/vdp1_list.cpp walks it, straight into what the chip draws.
static void v1_list(const std::uint8_t* vram, std::uint16_t erase_word, const Vdp1State& start) {
    const std::uint64_t tb0 = sceKernelGetSystemTimeWide();
    psp_sync();  // the GE may still read last frame's vertices and arena
    g_v1_wait_us += sceKernelGetSystemTimeWide() - tb0;
    struct BuildTimer {
        std::uint64_t t0;
        ~BuildTimer() { g_v1_build_us += sceKernelGetSystemTimeWide() - t0; }
    } build_timer{tb0};
    g_v1ncmds = 0, g_v1.regions.clear(), ++g_cgen, g_ccount = 0, g_v1clips.clear(), g_v1uses.clear();
    ++sat::g_mem_instance->vdp1_epoch;  // VRAM writes from here on are newer than this list's conversions
    if (g_v1_flush) g_v1_flush = false, ++g_tgen, g_tcount = 0, g_v1.used = 0;
    g_v1.nw = 0, g_v1.frame_used = 0, g_v1.erase = erase_word, g_v1.ready = false, g_v1.valid = true;
    V1Pen pen{g_v1v, g_v1_fx, g_v1_fy, 0.5f - g_v1_top, {}, {-1, -1}};
    int ncmds = 0;
    if (erase_word) {
        V1Cmd& c = g_v1cmds[ncmds++];
        c.kind = 2, c.flat = erase_word, c.clip = 0, c.tex = 0,
        g_v1clips.push_back({{0, 0, kVdp1FbWidth - 1, kVdp1FbHeight - 1}});
        v1_quad(pen, c, {-1, -1, kVdp1FbWidth, -1, kVdp1FbWidth, kVdp1FbHeight, -1, kVdp1FbHeight}, 0, 0, 0, 0);
    }
    int sys[2] = {start.sys_clip_x, start.sys_clip_y},
        user[4] = {start.user_clip[0], start.user_clip[1], start.user_clip[2], start.user_clip[3]};
    int local_x = start.local_x, local_y = start.local_y;
    std::uint32_t addr = 0, return_addr = 0;
    bool have_return = false;
    for (int commands = 0; commands < 20000; ++commands) {
        const std::uint8_t* const p = vram + addr;
        const std::uint32_t w0 = v1_pair(p), ctrl = w0 & 0xffffu;
        if (ctrl & 0x8000u) break;
        const unsigned cmd = ctrl & 0xfu;
        if (!(ctrl & 0x4000u) && cmd <= 10u) {
            const std::uint32_t wa = v1_pair(p + 12), wc = v1_pair(p + 20);
            const auto X = [](std::uint32_t w) { return int(w << 19) >> 19; };  // signed 13-bit values
            const auto Y = [](std::uint32_t w) { return int(w << 3) >> 19; };
            if (cmd < 7u && cmd != 3u) {
                int bx0 = 0, bx1 = 0, by0 = 0, by1 = 0;
                const std::uint32_t wb = v1_pair(p + 16), wd = v1_pair(p + 24), w4 = v1_pair(p + 4),
                                    pmod = w4 & 0xffffu, colr = w4 >> 16;
                int q[8] = {X(wa) + local_x, Y(wa) + local_y, X(wb) + local_x, Y(wb) + local_y,
                            X(wc) + local_x, Y(wc) + local_y, X(wd) + local_x, Y(wd) + local_y};
                V1Cmd& c = g_v1cmds[ncmds];
                c.kind = cmd < 4u ? 0 : 1, c.flat = std::uint16_t(colr);
                std::uint32_t w8 = 0;
                bool draw = true;
                int tex_w = 0, tex_h = 0;
                if (cmd < 4u) {
                    w8 = v1_pair(p + 8), tex_w = int((w8 >> 24) & 0x3fu) * 8, tex_h = int((w8 >> 16) & 0xffu);
                    draw = tex_w && tex_h;
                    if (cmd == 0u)
                        q[2] = q[4] = q[0] + tex_w - 1, q[3] = q[1], q[6] = q[0],
                        q[5] = q[7] = q[1] + tex_h - 1;  // the texture's own size
                    else if (cmd == 1u) {  // scaled
                        int x0 = q[0], y0 = q[1], x1 = q[4], y1 = q[5];
                        if (const int zp = int(ctrl >> 8) & 0xf) {
                            const int hz = zp & 3, vz = zp >> 2 & 3, xb = X(wb), yb = Y(wb);
                            x0 -= hz == 2   ? xb / 2
                                  : hz == 3 ? xb
                                            : 0,
                                y0 -= vz == 2   ? yb / 2
                                      : vz == 3 ? yb
                                                : 0,
                                x1 = x0 + xb, y1 = y0 + yb;
                        }
                        q[0] = q[6] = x0, q[1] = q[3] = y0, q[2] = q[4] = x1, q[5] = q[7] = y1;
                    }
                } else draw = colr != 0;
                if (draw) {
                    const bool inside = (pmod >> 10 & 1u) && !(pmod >> 9 & 1u);
                    if (pen.at[inside] < 0) {
                        V1Clip k{{0, 0, std::min(sys[0], kVdp1FbWidth - 1), std::min(sys[1], kVdp1FbHeight - 1)}};
                        if (inside)
                            k = {{std::max(0, user[0]), std::max(0, user[1]), std::min(k.c[2], user[2]),
                                  std::min(k.c[3], user[3])}};
                        pen.at[inside] = int(g_v1clips.size()), std::copy(k.c, k.c + 4, pen.clip[inside]),
                        g_v1clips.push_back(k);
                    }
                    const int* const k = pen.clip[inside];
                    bx0 = std::min(std::min(q[0], q[2]), std::min(q[4], q[6])),
                    bx1 = std::max(std::max(q[0], q[2]), std::max(q[4], q[6]));
                    by0 = std::min(std::min(q[1], q[3]), std::min(q[5], q[7])),
                    by1 = std::max(std::max(q[1], q[3]), std::max(q[5], q[7]));
                    draw = !(k[0] > k[2] || k[1] > k[3] || bx1 < k[0] || bx0 > k[2] || by1 < k[1] ||
                             by0 > k[3]);  // (else wholly outside)
                    c.clip = std::uint16_t(pen.at[inside]);
                }
                if (draw && cmd < 4u) {
                    const int use = v1_texture(pmod, colr, w8 & 0xffffu, w8 >> 16, vram);
                    draw = use >= 0, c.tex = std::uint16_t(use);
                }
                if (pen.w + 256 > g_v1v + kV1Words || ncmds + 1 >= kV1Cmds) break;
                if (draw && cmd < 5u) {
                    v1_quad(pen, c, q, ctrl >> 4 & 3u, tex_w, tex_h, (w0 >> 16) ? fade_get(p) : 0u);
                    if (bx0 < -700 || by0 < -700 || bx1 > 2100 ||
                        by1 > 2100) {  // (far off: kept within what the chip takes)
                        const int n = c.words;
                        for (std::uint32_t *w = g_v1v + c.first + n - 3, i = 0; i < c.count; ++i, w += n) {
                            float f[2];
                            std::memcpy(f, w, 8), f[0] = std::clamp(f[0], -1024.0f, 3071.0f),
                                                  f[1] = std::clamp(f[1], -1024.0f, 3071.0f), std::memcpy(w, f, 8);
                        }
                    }
                    ++ncmds;
                } else if (draw) {  // polyline (four sides) or line: two corners a line
                    std::uint32_t*& w = pen.w;
                    const int cnt = cmd == 5u ? 4 : 1;
                    c.first = std::uint32_t(w - g_v1v), c.count = std::uint16_t(2 * cnt), c.lines = true,
                    c.fade = false, c.words = 3;
                    for (int j = 0; j < 2 * cnt; ++j) {
                        const int n = ((j + 1) / 2) & 3;
                        const float f[3] = {(float(q[2 * n]) + 0.5f) * pen.fx, (float(q[2 * n + 1]) + pen.oy) * pen.fy,
                                            0.0f};
                        std::memcpy(w, f, 12), w += 3;
                    }
                    ++ncmds;
                }
            } else if (cmd == 8u) user[0] = X(wa), user[1] = Y(wa), user[2] = X(wc), user[3] = Y(wc), pen.at[1] = -1;
            else if (cmd == 9u) sys[0] = X(wc), sys[1] = Y(wc), pen.at[0] = pen.at[1] = -1;
            else if (cmd == 10u) local_x = X(wa), local_y = Y(wa);
        }
        switch (ctrl >> 12 & 3u) {
            case 0: addr += 0x20; break;
            case 1: addr = (w0 >> 16) * 8u; break;
            case 2: return_addr = addr + 0x20, have_return = true, addr = (w0 >> 16) * 8u; break;
            case 3: addr = have_return ? return_addr : addr + 0x20, have_return = false; break;
        }
        addr &= 0x7ffe0u;
    }
    g_v1ncmds = ncmds, g_v1.nw = std::size_t(pen.w - g_v1v);
}

// The race lies between two black bands of the game's own (lines 0-7 and 208-223 of 224), drawn on a scroll screen over
// the sprites. With g_psp_fill they are left out: the lines between them take the whole screen. The bands are looked
// for, not assumed: rows of cells without a hole, from edge to edge, at the top and at the bottom.
bool g_psp_fill = false;
static int g_crop_top = 0, g_crop_bottom = 0;   // lines left out now
static std::uint64_t g_nfull[4] = {};           // by layer: its rows of cells without a hole

static std::uint32_t v1_abgr(std::uint16_t w) {  // raw VDP1 word -> opaque ABGR8888 through CRAM
    const std::uint16_t c = (w & 0x8000u) ? w : g_cram555[w & 0x7FFu];
    const std::uint32_t r = c & 31u, g = (c >> 5) & 31u, b = (c >> 10) & 31u;
    return 0xff000000u | ((b << 3 | b >> 2) << 16) | ((g << 3 | g >> 2) << 8) | (r << 3 | r >> 2);
}

// sceGuDrawArray's four commands without its stall-address update, a system call for each draw: the list goes to the GE
// at the next call that moves it on (sceGuFinish at the latest).
static inline void ge_draw(int prim, int vtype, int count, const void* verts) {
    const unsigned a = unsigned(reinterpret_cast<std::uintptr_t>(verts));
    sceGuSendCommandi(0x12, vtype);
    sceGuSendCommandi(0x10, int((a >> 8) & 0xf0000u));
    sceGuSendCommandi(0x01, int(a & 0xffffffu));
    sceGuSendCommandi(0x04, (prim << 16) | count);
}

static void v1_draw(int disp_w, int disp_h) {
    if (!g_v1.valid || !g_v1ncmds) return;
    const V1Cmd* const cmds_end = g_v1cmds + g_v1ncmds;
    const float top = float(g_crop_top);
    const float fx = float(kScreenWidth) / float(disp_w),
                fy = float(kScreenHeight) / float(disp_h - g_crop_top - g_crop_bottom);
    if (!g_v1.ready || fx != g_v1_fx || fy != g_v1_fy || top != g_v1_top) {
        const bool moved =
            fx != g_v1_fx || fy != g_v1_fy || top != g_v1_top;  // (another size than the last picture's: seldom)
        if (!g_v1.ready) {
            for (auto& r : g_v1.regions) {
                for (int i = 0; i < r.second; ++i) {
                    const std::uint16_t w = r.first[i];
                    if (w) r.first[i] = (w & 0x8000u) ? w : g_cram555[w & 0x7FFu];
                }
                sceKernelDcacheWritebackRange(r.first, unsigned(r.second) * 2u);  // (it may sit in the kept arena)
            }
            if (g_v1.frame_used) sceKernelDcacheWritebackRange(g_v1frame, unsigned(g_v1.frame_used));
        }
        for (const V1Cmd* cp = g_v1cmds; cp != cmds_end; ++cp) {
            const V1Cmd& c = *cp;
            if (!moved && !(c.fade && c.kind)) continue;
            const int n = c.words;
            std::uint32_t* v = g_v1v + c.first + n - 3;
            const std::uint32_t col = c.fade && c.kind ? v1_abgr(c.flat) & 0xffffffu : 0;
            for (int i = 0; i < c.count; ++i, v += n) {
                if (moved) {
                    float x, y;
                    std::memcpy(&x, v, 4), std::memcpy(&y, v + 1, 4);
                    x = x / g_v1_fx * fx, y = (y / g_v1_fy + g_v1_top - top) * fy;
                    std::memcpy(v, &x, 4), std::memcpy(v + 1, &y, 4);
                }
                if (col) v[-1] = (v[-1] & 0xff000000u) | col;
            }
        }
        g_v1_fx = fx, g_v1_fy = fy, g_v1_top = top;
        sceKernelDcacheWritebackRange(g_v1v, unsigned(g_v1.nw * 4));
        g_v1.ready = true;
    }
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    sceGuClutMode(GU_PSM_5551, 0, 0xff, 0);
    int clip = -1, tex_on = -1, fmt = -1, flat = -1, use = -1;
    bool fading = false, hidden = false;
    const auto set_fade = [&fading](bool on) {
        if (on == fading) return;
        fading = on;
        if (on) {
            sceGuEnable(GU_BLEND);
            sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
            sceGuShadeModel(GU_SMOOTH);
            sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);
        } else {
            sceGuDisable(GU_BLEND);
            sceGuShadeModel(GU_FLAT);
            sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
        }
    };
    const void* tex = nullptr;
    const std::uint16_t* clut = nullptr;
    int vtype = 0;
    const std::uint32_t* next =
        nullptr;  // where the chip's own corner pointer stands: after a draw it goes on from the last corner
    for (const V1Cmd* cp = g_v1cmds; cp != cmds_end; ++cp) {
        const V1Cmd& c = *cp;
        // Only what changes: a list is hundreds of commands and most share the clip, the palette or the texture.
        if (c.clip != clip) {
            const int* k = g_v1clips[clip = c.clip].c;
            const int x0 = std::clamp(int(float(k[0]) * fx), 0, kScreenWidth),
                      y0 = std::clamp(int((float(k[1]) - top) * fy), 0, kScreenHeight);
            const int x1 = std::clamp(int(float(k[2] + 1) * fx + 0.999f), 0, kScreenWidth),
                      y1 = std::clamp(int((float(k[3] + 1) - top) * fy + 0.999f), 0, kScreenHeight);
            hidden = x1 <= x0 || y1 <= y0;
            if (!hidden) sceGuScissor(x0, y0, x1 - x0, y1 - y0);
        }
        if (hidden) continue;
        set_fade(c.fade);
        const int textured = c.kind == 0;
        if (textured != tex_on) {
            if (textured) sceGuEnable(GU_TEXTURE_2D);
            else sceGuDisable(GU_TEXTURE_2D);
            tex_on = textured;
        }
        if (textured) {
            if (int(c.tex) != use) {
                const V1Use& t = g_v1uses[use = c.tex];
                if (t.fmt != 2 && t.clut != clut) sceGuClutLoad(t.clut_n / 8, t.clut), clut = t.clut;
                if (t.tex != tex || int(t.fmt) != fmt) {
                    if (int(t.fmt) != fmt)
                        sceGuTexMode(t.fmt == 0 ? GU_PSM_T4 : t.fmt == 1 ? GU_PSM_T8 : GU_PSM_5551, 0, 0, GU_FALSE);
                    sceGuTexImage(0, t.tw, t.th, t.stride, t.tex);
                    sceGuTexFlush();
                    tex = t.tex, fmt = int(t.fmt);
                }
            }
        } else if (!c.fade && int(c.flat) != flat) {  // one colour for all its corners
            flat = int(c.flat);
            sceGuSendCommandi(0x55, int(v1_abgr(c.flat) & 0xffffffu));
            sceGuSendCommandi(0x58, 0xff);
        }
        const int vt = (textured ? GU_TEXTURE_32BITF : 0) | (c.fade ? GU_COLOR_8888 : 0) | GU_VERTEX_32BITF |
                       GU_TRANSFORM_2D,
                  prim = c.lines ? GU_LINES : GU_TRIANGLE_STRIP;
        const std::uint32_t* const v = g_v1v + c.first;
        if (vt == vtype && v == next) sceGuSendCommandi(0x04, (prim << 16) | c.count);
        else ge_draw(prim, vt, c.count, v);
        vtype = vt, next = v + c.count * c.words;
    }
    set_fade(false);
    sceGuScissor(0, 0, kScreenWidth, kScreenHeight);
    sceGuEnable(GU_TEXTURE_2D);
    sceGuTexMode(GU_PSM_5551, 0, 0, GU_FALSE);
}

bool psp_vdp1_gpu() { return kGpuVdp1; }

// ---- VDP2 NBG on the GPU: 4-bit 8x8/16x16 cell layers drawn as sprites from a tile atlas ----
// The atlas mirrors VRAM as T4 tiles: 16384 cells of 32 bytes (the VRAM cell index = charnum) in 4 pages of 64x64 cells
// (512x512 T4, nibbles swapped for the GE). A cell is reconverted only when its 32 bytes differ from the atlas. Each
// layer gets a CLUT of 128 palettes (16 entries each, the used ones filled; dot 0 = alpha 0 when it is the transparent
// code); sprites are batched by (page, palette). Layers that use flips, windows, or other colour depths are refused
// (nbg_gpu_build returns false) and stay on the line cache.
constexpr bool kGpuNbg = kGpuComp && true;
constexpr int kAtlasPages = 4, kAtlasCells = 16384, kNbgMaxItems = 1536;
alignas(64) static std::uint32_t g_atlas[kAtlasPages][512 * 64];  // 512x512 T4 = 256 bytes a row = 64 words
static std::uint32_t g_cell_stamp[kAtlasCells];
static std::uint8_t g_cell_empty[kAtlasCells];
static std::uint32_t g_nbg_stamp = 0;
static int g_atlas_lo[kAtlasPages], g_atlas_hi[kAtlasPages];  // dirty cell rows of each page this render
struct NbgVtx {
    std::uint16_t u, v;
    std::int16_t x, y, z;
};
alignas(64) static NbgVtx g_nbgv[4 * kNbgMaxItems * 2];
alignas(64) static std::uint16_t
    g_nclut[4][128 * 16];  // per layer: 128 palettes of 16 entries (only the used ones are filled)
struct NbgBatch {
    int key, first, count;  // key = page * 128 + palette
};
static NbgBatch g_nbatch[4][4 * 128];
static int g_nbn[4];
static bool g_lgpu[4];
struct NbgItem {
    std::uint8_t i, j;
    std::uint16_t cell;  // VRAM cell index (atlas index)
    std::uint8_t slot;
};
static NbgItem g_nitems[kNbgMaxItems];

static inline std::uint32_t swap_nib(std::uint32_t w) { return ((w >> 4) & 0x0f0f0f0fu) | ((w << 4) & 0xf0f0f0f0u); }

// Brings atlas cell idx up to date with VRAM (once per render); returns true when it had to be rewritten.
static bool atlas_cell(const std::uint8_t* vram, int idx) {
    if (g_cell_stamp[idx] == g_nbg_stamp) return false;
    g_cell_stamp[idx] = g_nbg_stamp;
    const std::uint8_t* s = vram + std::size_t(idx) * 32u;
    const int page = idx >> 12, c = idx & 4095, cx = c & 63, cy = c >> 6;
    std::uint32_t* d = &g_atlas[page][cy * 8 * 64 + cx];
    std::uint32_t any = 0;
    bool dirty = false;
    for (int r = 0; r < 8; ++r) {
        std::uint32_t w;
        std::memcpy(&w, s + 4 * r, 4);
        any |= w;
        w = swap_nib(w);
        std::uint32_t* p = d + r * 64;
        if (*p != w) *p = w, dirty = true;
    }
    g_cell_empty[idx] = any == 0u;
    if (dirty) {
        if (cy < g_atlas_lo[page]) g_atlas_lo[page] = cy;
        if (cy > g_atlas_hi[page]) g_atlas_hi[page] = cy;
    }
    return dirty;
}

// A window that hides nothing on screen (e.g. parked off-screen) does not stop the GPU path; cached per layer by its
// parameters.
static bool nbg_window_trivial(int k, const Nbg& L, int cw, int ch) {
    if (!(L.wctl & 0x0au)) return true;
    std::uint32_t key = 2166136261u;
    auto mix = [&key](std::uint32_t v) { key = (key ^ v) * 16777619u; };
    mix(L.wctl), mix(std::uint32_t(cw)), mix(std::uint32_t(ch));
    for (int i = 0; i < 2; ++i)
        mix(std::uint32_t(L.wx0[i])), mix(std::uint32_t(L.wy0[i])), mix(std::uint32_t(L.wx1[i])),
            mix(std::uint32_t(L.wy1[i]));
    static std::uint32_t wkey[4];
    static bool wtriv[4], wset[4];
    if (wset[k] && wkey[k] == key) return wtriv[k];
    static std::uint8_t vis[512];
    bool triv = true;
    for (int y = 0; y < ch && triv; ++y) {
        const int vn = L.window_mask(y, cw, vis);
        triv = vn < 0 || vn == cw;
    }
    wkey[k] = key, wtriv[k] = triv, wset[k] = true;
    return triv;
}

// What a layer's sprites were built from: with the same registers over the same VRAM and CRAM they are drawn as they
// are.
struct NbgKey {
    std::uint32_t v[24];
    bool operator==(const NbgKey& o) const { return std::memcmp(v, o.v, sizeof v) == 0; }
};
static NbgKey g_nkey[4];
static bool g_nkey_ok[4];
static NbgKey nbg_key(const Nbg& L, int cw, int ch) {
    return {{sat::g_machine_ptr->display_gen,
             std::uint32_t(cw),
             std::uint32_t(ch | g_crop_top << 12 | g_crop_bottom << 20),
             L.scx,
             L.scy,
             L.char_size,
             L.colors,
             L.transparent_code,
             L.craof,
             L.cram_mode,
             L.raplsz,
             L.map_hi,
             L.pncn,
             L.wctl,
             L.mp[0],
             L.mp[2],
             L.mp[4],
             L.mp[6],
             std::uint32_t(L.wx0[0]) << 16 | std::uint32_t(L.wx1[0]),
             std::uint32_t(L.wy0[0]) << 16 | std::uint32_t(L.wy1[0]),
             std::uint32_t(L.wx0[1]) << 16 | std::uint32_t(L.wx1[1]),
             std::uint32_t(L.wy0[1]) << 16 | std::uint32_t(L.wy1[1]),
             0,
             0}};
}

static void find_bands(const int* order, int above, int ch) {
    static int missed = 0, layer = -1;  // the scroll screen that has them
    int top = 0, bottom = 0;
    if (g_psp_fill) {
        // While its screen is drawn another way (a window: the best times over the demo race) its rows are not known:
        // as it was.
        if (layer >= 0 && g_crop_top + g_crop_bottom > 0 && !g_lgpu[layer]) return void(missed = 0);
        const int rows = ch / 8;
        for (int j = 0; j < above && top + bottom == 0; ++j) {
            if (!g_lgpu[order[j]]) continue;
            const std::uint64_t full = g_nfull[order[j]];
            int t = 0, b = 0;
            while (t < rows && ((full >> t) & 1u)) ++t;
            while (b < rows - t && ((full >> (rows - 1 - b)) & 1u)) ++b;
            if (4 * t <= rows && 4 * b <= rows && t + b > 0)
                top = t, bottom = b, layer = order[j];  // (more: a covered screen)
        }
        if (top + bottom > 0) missed = 0;
        else if (++missed < 30) return;  // (being redrawn: as it was)
    }
    if (top + bottom == 0) layer = -1;
    g_crop_top = top * 8, g_crop_bottom = bottom * 8;
}

static bool nbg_gpu_build_layer(int k, int cw, int ch);
static bool nbg_gpu_build(int k, int cw, int ch) {
    const NbgKey key = nbg_key(g_nbg[k], cw, ch);
    if (g_nkey_ok[k] && g_nkey[k] == key) return true;
    g_nkey_ok[k] = nbg_gpu_build_layer(k, cw, ch);
    g_nkey[k] = key;
    return g_nkey_ok[k];
}

static bool nbg_gpu_build_layer(int k, int cw, int ch) {
    const Nbg& L = g_nbg[k];
    if (L.colors != 0u || L.bitmap || cw > 352 || ch > 256 || !nbg_window_trivial(k, L, cw, ch)) return false;
    const std::uint64_t t0 = sceKernelGetSystemTimeWide();
    const int ox = int(L.scx & 7u), oy = int(L.scy & 7u);
    const int ncols = (cw + ox + 7) / 8, nrows = (ch + oy + 7) / 8;
    if (ncols * nrows > kNbgMaxItems) return false;
    const std::uint32_t X0 = L.scx & ~7u, Y0 = L.scy & ~7u;
    const std::uint32_t cs = L.char_size ? 4u : 3u, cpr = L.char_size ? 32u : 64u, wb = L.one_word ? 2u : 4u;
    const std::uint32_t page_bytes = cpr * cpr * wb;
    const std::uint32_t pws = L.plane_w == 1024u ? 10u : 9u, phs = L.plane_h == 1024u ? 10u : 9u;
    const std::uint32_t pwp = L.plane_w >> 9, wmask = L.plane_w - 1u,
                        fwmask = L.field_w - 1u;  // plane width in pages (1 or 2)
    bool pal_used[128] = {};
    int n = 0;
    std::uint64_t full = 0;
    unsigned conv = 0;
    for (int j = 0; j < nrows; ++j) {
        const std::uint32_t py = (Y0 + std::uint32_t(j) * 8u) & (L.field_h - 1u);
        const std::uint32_t ly = py & (L.plane_h - 1u);
        const int row_first = n;
        const std::uint32_t plane_row = (py >> phs) * 4u, page_row = (ly >> 9) * pwp,
                            cell_row = ((ly & 511u) >> cs) * cpr;
        for (int i = 0; i < ncols; ++i) {
            const std::uint32_t px = (X0 + std::uint32_t(i) * 8u) & fwmask;
            const std::uint32_t lx = px & wmask;
            const std::uint32_t plane = plane_row + (px >> pws);
            std::uint32_t map = (L.map_hi << 6) | ((L.mp[plane / 2u] >> ((plane & 1u) * 8u)) & 63u);
            if (L.raplsz & 1u) map &= ~1u;
            if (L.raplsz >= 2u) map &= ~2u;
            const std::uint32_t page = page_row + (lx >> 9);
            const std::uint32_t pn = (map + page) * page_bytes + (cell_row + ((lx & 511u) >> cs)) * wb;
            const std::uint32_t w0 = L.v16(pn);
            std::uint32_t palette, charnum;
            bool hf, vf;
            if (!L.one_word) {
                vf = (w0 >> 15) & 1u, hf = (w0 >> 14) & 1u;
                palette = w0 & 0x7fu, charnum = L.v16(pn + 2u) & 0x7fffu;
            } else {
                const std::uint32_t scn = L.pncn & 31u;
                palette = (((w0 >> 12) & 15u) | (((L.pncn >> 5) & 7u) << 4));
                if (!((L.pncn >> 14) & 1u)) {
                    vf = (w0 >> 11) & 1u, hf = (w0 >> 10) & 1u;
                    const std::uint32_t cn = w0 & 0x3ffu;
                    charnum = L.char_size == 0u ? ((scn << 10) | cn) : (((scn >> 2) << 12) | (cn << 2) | (scn & 3u));
                } else {
                    vf = hf = false;
                    const std::uint32_t cn = w0 & 0xfffu;
                    charnum =
                        L.char_size == 0u ? (((scn >> 2) << 12) | cn) : (((scn >> 4) << 14) | (cn << 2) | (scn & 3u));
                }
            }
            if (hf || vf) return false;  // flipped cells: the line cache handles them
            const std::uint32_t sub =
                L.char_size ? (((ly >> 3) & 1u) * 2u + ((lx >> 3) & 1u)) : 0u;  // 8x8 cell inside a 16x16 character
            const int idx = int((charnum + sub) & 0x3fffu);
            if (atlas_cell(L.vram, idx)) ++conv;
            if (L.transparent_code && g_cell_empty[idx]) continue;
            const std::uint32_t pal = palette & 127u;
            pal_used[pal] = true;
            NbgItem& it = g_nitems[n++];
            it.i = std::uint8_t(i), it.j = std::uint8_t(j), it.cell = std::uint16_t(idx), it.slot = std::uint8_t(pal);
        }
        if (n - row_first == ncols && oy == 0 && j < 64) full |= std::uint64_t(1) << j;
    }
    g_nfull[k] = full;
    // In nbg_gpu_build(int k, int cw, int ch) in renderer_psp.cpp, sostituisci il blocco di aggiornamento CLUT con:
        int min_slot = 128, max_slot = -1;
        for (int s = 0; s < 128; ++s) {
            if (!pal_used[s]) continue;
            if (s < min_slot) min_slot = s;
            if (s > max_slot) max_slot = s;
            for (int d = 0; d < 16; ++d)
                g_nclut[k][s * 16 + d] =
                    (d == 0 && L.transparent_code)
                        ? std::uint16_t(0)
                        : std::uint16_t(L.cram555((L.craof << 8) + (std::uint32_t(s) << 4) + std::uint32_t(d)) |
                                        0x8000u);
        }
        if (max_slot >= min_slot) {
            sceKernelDcacheWritebackRange(&g_nclut[k][min_slot * 16],
                                          unsigned((max_slot - min_slot + 1) * 16) * unsigned(sizeof(std::uint16_t)));
        }
        // screen position of the cell edges: 8 VDP2 dots -> kScreenWidth / cw x kScreenHeight / ch, one rounding shared
        // by neighbouring cells
        int xs[48], ys[36];
        for (int i = 0; i <= ncols; ++i)
            xs[i] = int(std::floor(float(8 * i - ox) * float(kScreenWidth) / float(cw) + 0.5f));
        for (int j = 0; j <= nrows; ++j)
            ys[j] = int(std::floor(
                float(8 * j - oy - g_crop_top) * float(kScreenHeight) / float(ch - g_crop_top - g_crop_bottom) + 0.5f));
        int cnt[4 * 128] = {}, pos[4 * 128];
        for (int m = 0; m < n; ++m) ++cnt[(g_nitems[m].cell >> 12) * 128 + g_nitems[m].slot];
        const int v0k = k * kNbgMaxItems * 2;  // each layer has its own part of g_nbgv: it can stay between frames
        int nb = 0, v = v0k;
        for (int key = 0; key < 4 * 128; ++key) {
            if (!cnt[key]) continue;
            pos[key] = v;
            g_nbatch[k][nb++] = {key, v, cnt[key] * 2};
            v += cnt[key] * 2;
        }
    for (int m = 0; m < n; ++m) {
        const NbgItem& it = g_nitems[m];
        const int key = (it.cell >> 12) * 128 + it.slot, c = it.cell & 4095;
        const std::uint16_t u0 = std::uint16_t((c & 63) * 8), v0 = std::uint16_t((c >> 6) * 8);
        NbgVtx* a = &g_nbgv[pos[key]];
        pos[key] += 2;
        a[0] = {u0, v0, std::int16_t(xs[it.i]), std::int16_t(ys[it.j]), 0};
        a[1] = {std::uint16_t(u0 + 8), std::uint16_t(v0 + 8), std::int16_t(xs[it.i + 1]), std::int16_t(ys[it.j + 1]),
                0};
    }
    g_nbn[k] = nb;
    if (v > v0k) sceKernelDcacheWritebackRange(&g_nbgv[v0k], unsigned(v - v0k) * unsigned(sizeof(NbgVtx)));
    NbgDiag& dg = g_ndiag[k];
    ++dg.gpu_r, dg.gpu_cells += unsigned(n), dg.gpu_conv += conv, dg.gpu_batches += unsigned(nb);
    const std::uint64_t dt = sceKernelGetSystemTimeWide() - t0;
    dg.gpu_us += dt, g_prof_nbg_us += dt;
    return true;
}

static void nbg_gpu_draw(int k) {
    constexpr int vt = GU_TEXTURE_16BIT | GU_VERTEX_16BIT | GU_TRANSFORM_2D;
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    sceGuTexMode(GU_PSM_T4, 0, 0, GU_FALSE);
    sceGuClutMode(GU_PSM_5551, 0, 0xff, 0);
    int cur_page = -1;
    for (int b = 0; b < g_nbn[k]; ++b) {
        const NbgBatch& bt = g_nbatch[k][b];
        const int page = bt.key >> 7, slot = bt.key & 127;
        sceGuClutLoad(2, &g_nclut[k][slot * 16]);
        if (page != cur_page) sceGuTexImage(0, 512, 512, 512, g_atlas[page]), cur_page = page;
        sceGuTexFlush();
        ge_draw(GU_SPRITES, vt, bt.count, &g_nbgv[bt.first]);
    }
    sceGuTexMode(GU_PSM_5551, 0, 0, GU_FALSE);
}

static void nbg_row(int k, int y, int cw) {  // computes one row of a layer into its cache (window applied)
    static std::uint8_t vis[512];
    const Nbg& L = g_nbg[k];
    std::uint16_t* const dst = &g_lcache[k][y * 512];
    alignas(16) static std::uint16_t tmp[512];
    std::uint16_t* const o = g_lchk[k] ? tmp : dst;  // age check: compute aside, compare with the cached row
    const int vn = L.window_mask(y, cw, vis);
    if (vn == 0) {
        std::fill(o, o + cw, std::uint16_t(0));
    } else {
        L.line(y, cw, o);
        if (vn > 0)
            for (int x = 0; x < cw; ++x)
                if (!vis[x]) o[x] = 0;
    }
    if (g_lchk[k] && std::memcmp(tmp, dst, std::size_t(cw) * 2u) != 0)
        g_lchg[k] = true, std::memcpy(dst, tmp, std::size_t(cw) * 2u);
    g_lvalid[k][y] = 1;
}

void psp_render_frame(const Vdp2View& vdp2, const Vdp1View& /*vdp1*/) {
    if (!g_gu_initialized) psp_init();
    psp_present();  // the GE must be done with the previous list and buffers before they are rewritten

    sceGuStart(GU_DIRECT, g_display_list);

    // Read VDP2 backdrop color (BKTA register at 0xAC/0xAE -> VRAM word address)
    unsigned int clear_color = 0xFF000000;
    if (vdp2.regs && vdp2.vram) {
        const std::uint16_t bktau = (std::uint16_t(vdp2.regs[0xAC]) << 8) | vdp2.regs[0xAD];
        const std::uint16_t bktal = (std::uint16_t(vdp2.regs[0xAE]) << 8) | vdp2.regs[0xAF];
        const std::uint32_t addr = ((std::uint32_t(bktau & 0x07u) << 17) | (std::uint32_t(bktal) << 1)) & 0x7FFFEu;
        const std::uint16_t rgb555 = (std::uint16_t(vdp2.vram[addr]) << 8) | vdp2.vram[addr + 1];
        const unsigned int r = ((rgb555 >> 0) & 0x1Fu) * 255u / 31u;
        const unsigned int g = ((rgb555 >> 5) & 0x1Fu) * 255u / 31u;
        const unsigned int b = ((rgb555 >> 10) & 0x1Fu) * 255u / 31u;
        clear_color = 0xFF000000u | (b << 16) | (g << 8) | r;
    }
    sceGuClearColor(clear_color);
    sceGuClear(GU_COLOR_BUFFER_BIT);  // (the depth test is never on)

    if (vdp2.sprite) {
        const std::uint8_t* cram = vdp2.cram;
        if (cram)
            for (std::uint32_t i = 0; i < 2048u; ++i)
                g_cram555[i] = std::uint16_t(((std::uint16_t(cram[2 * i]) << 8) | cram[2 * i + 1]) | 0x8000u);
        int cw = 320, ch = 224;
        if (vdp2.regs) display_size(vdp2.regs, cw, ch);
        g_rbg0.setup(vdp2);
        g_dbg_empty = g_dbg_rbg = 0;
        // NBG layers by priority (high first); those above the sprite priority are drawn over it, the rest only where
        // it is empty.
        int order[4], nl_count = 0;
        const int sprite_prio = vdp2.regs ? int(g_rbg0.reg(0xf0) & 7u) : 7;
        for (int k = 0; k < 4; ++k) {
            g_nbg[k].setup_nbg(vdp2, k);
            if (!g_nbg[k].on) continue;
            if (!kNbgOverSprite && g_nbg[k].prio > sprite_prio) continue;  // NBG2/3 draw tile garbage over the scene
            int j = nl_count++;
            while (j > 0 && g_nbg[order[j - 1]].prio < g_nbg[k].prio) order[j] = order[j - 1], --j;
            order[j] = k;
        }
        int above = 0;
        while (above < nl_count && g_nbg[order[above]].prio > sprite_prio) ++above;
        std::uint16_t* nl[4] = {};
        const bool gpu_comp = kGpuComp && !g_rbg0.on;
        {
            std::uint32_t cram_h = 2166136261u;
            if (cram)
                for (int i = 0; i < 4096; i += 4)
                    cram_h = (cram_h ^ (std::uint32_t(cram[i]) | std::uint32_t(cram[i + 1]) << 8 |
                                        std::uint32_t(cram[i + 2]) << 16 | std::uint32_t(cram[i + 3]) << 24)) *
                             16777619u;
            bool used[4] = {};
            static std::uint32_t seen_gen = ~0u;  // the atlas cells stay checked while the latched VRAM is the same
            if (seen_gen != sat::g_machine_ptr->display_gen) seen_gen = sat::g_machine_ptr->display_gen, ++g_nbg_stamp;
            for (int p = 0; p < kAtlasPages; ++p) g_atlas_lo[p] = 64, g_atlas_hi[p] = -1;
            for (int k = 0; k < 4; ++k) g_lgpu[k] = false;
            for (int oi = 0; oi < nl_count; ++oi) {
                const int k = order[oi];
                const Nbg& L = g_nbg[k];
                used[k] = true;
                if (kGpuNbg && gpu_comp) {
                    if (nbg_gpu_build(k, cw, ch)) {  // drawn by the GPU: no line cache for this layer
                        g_lgpu[k] = true, g_lsig[k] = 0;
                        continue;
                    }
                    ++g_ndiag[k].gpu_fail;
                }
                std::uint32_t h = cram_h;
                auto mix = [&h](std::uint32_t v) { h = (h ^ v) * 16777619u; };
                mix(std::uint32_t(cw)), mix(std::uint32_t(ch)), mix(L.char_size), mix(L.colors),
                    mix(L.transparent_code), mix(L.craof);
                mix(L.cram_mode), mix(L.raplsz), mix(L.map_hi), mix(L.pncn), mix(L.one_word), mix(L.wctl);
                for (int i = 0; i < 8; ++i) mix(std::uint32_t(L.mp[i]));
                for (int i = 0; i < 2; ++i)
                    mix(std::uint32_t(L.wx0[i])), mix(std::uint32_t(L.wy0[i])), mix(std::uint32_t(L.wx1[i])),
                        mix(std::uint32_t(L.wy1[i]));
                ++g_ndiag[k].renders;
                const bool sig_changed = h != g_lsig[k];
                if (sig_changed || ++g_lage[k] > g_lreuse[k]) {
                    ++(sig_changed ? g_ndiag[k].inv_sig : g_ndiag[k].inv_age);
                    g_lsig[k] = h, g_lage[k] = 0;
                    g_lchk[k] = !sig_changed, g_lchg[k] = false;
                    if (sig_changed) g_lreuse[k] = kNbgReuse;
                    std::fill(g_lvalid[k], g_lvalid[k] + 256, std::uint8_t(0));
                    g_lscx[k] = int(L.scx), g_lscy[k] = int(L.scy);
                    static std::uint8_t vtmp[512];
                    bool triv = true;
                    for (int yy = 0; yy < ch && triv; ++yy) {
                        const int vn = L.window_mask(yy, cw, vtmp);
                        triv = vn < 0 || vn == cw;
                    }
                    g_ltriv[k] = triv;
                } else if (int(L.scx) != g_lscx[k] || int(L.scy) != g_lscy[k]) {
                    // Same layer, scrolled: the rows already computed move by (dx, dy); only the dots that come in are
                    // computed.
                    int dx = int((L.scx - std::uint32_t(g_lscx[k])) & 0x7ffu),
                        dy = int((L.scy - std::uint32_t(g_lscy[k])) & 0x7ffu);
                    if (dx >= 1024) dx -= 2048;
                    if (dy >= 1024) dy -= 2048;
                    g_lscx[k] = int(L.scx), g_lscy[k] = int(L.scy);
                    if (g_ltriv[k] && std::abs(dx) < cw && std::abs(dy) < ch) {
                        const std::uint64_t st0 = sceKernelGetSystemTimeWide();
                        ++g_ndiag[k].shifts;
                        std::uint8_t* valid = g_lvalid[k];
                        const int y_a = dy >= 0 ? 0 : ch - 1, y_b = dy >= 0 ? ch : -1,
                                  y_s = dy >= 0 ? 1 : -1;  // never read a row already moved
                        for (int yy = y_a; yy != y_b; yy += y_s) {
                            const int src = yy + dy;
                            std::uint16_t* d = &g_lcache[k][yy * 512];
                            if (src < 0 || src >= ch || !valid[src]) {
                                valid[yy] = 0;
                                continue;
                            }
                            const std::uint16_t* sr = &g_lcache[k][src * 512];
                            if (dx >= 0) {
                                std::memmove(d, sr + dx, std::size_t(cw - dx) * 2u);
                                if (dx > 0) L.line(yy, cw, d, cw - dx);
                            } else {
                                std::memmove(d - dx, sr, std::size_t(cw + dx) * 2u);
                                L.line(yy, -dx, d, 0);
                            }
                            valid[yy] = 1;
                            ++g_ndiag[k].rows_edge;
                        }
                        g_ndiag[k].shift_us += sceKernelGetSystemTimeWide() - st0;
                    } else {
                        ++(g_ltriv[k] ? g_ndiag[k].inv_scroll : g_ndiag[k].inv_nontriv);
                        std::fill(g_lvalid[k], g_lvalid[k] + 256, std::uint8_t(0));
                    }
                }
            }
            for (int k = 0; k < 4; ++k)
                if (!used[k]) g_lsig[k] = 0;
            if (const int t0 = g_crop_top, b0 = g_crop_bottom; kGpuNbg && gpu_comp) {
                find_bands(order, above, ch);
                if (t0 != g_crop_top || b0 != g_crop_bottom)  // (the cells' places on the screen again)
                    for (int oi = 0; oi < nl_count; ++oi)
                        if (g_lgpu[order[oi]]) nbg_gpu_build(order[oi], cw, ch);
            } else {
                g_crop_top = g_crop_bottom = 0;
            }
            for (int p = 0; p < kAtlasPages; ++p)
                if (g_atlas_hi[p] >= g_atlas_lo[p])
                    sceKernelDcacheWritebackRange(&g_atlas[p][g_atlas_lo[p] * 8 * 64],
                                                  unsigned(g_atlas_hi[p] - g_atlas_lo[p] + 1) * 8u * 256u);
        }
        if (gpu_comp) {
            const std::uint64_t t0 = sceKernelGetSystemTimeWide();
            const int rows = std::min(ch, 256);
            for (int j = 0; j < nl_count; ++j) {
                const int k = order[j];
                if (g_lgpu[k]) continue;
                const std::uint64_t kt0 = sceKernelGetSystemTimeWide();
                for (int y = 0; y < rows; ++y)
                    if (!g_lvalid[k][y]) nbg_row(k, y, cw), ++g_ndiag[k].rows_full;
                g_ndiag[k].full_us += sceKernelGetSystemTimeWide() - kt0;
                if (g_lchk[k]) {  // age check done: unchanged -> back off (staggered per layer), changed -> reuse
                                  // tightly again
                    g_lreuse[k] = g_lchg[k] ? kNbgReuse : std::min(g_lreuse[k] * 2 + 1, kNbgReuseMax) - (k & 1);
                    g_lchk[k] = false;
                }
                sceKernelDcacheWritebackRange(g_lcache[k], std::size_t(rows) * 512u * 2u);
            }
            const std::uint64_t t1 = sceKernelGetSystemTimeWide();
            for (int y = 0; y < rows && !kGpuVdp1; ++y) {  // sprite layer to RGB555 | 0x8000 (0 = empty)
                std::uint16_t* d = &g_vdp1_tex[y * 512];
                if (!sprite_prio || !vdp2.sprite) {
                    std::fill(d, d + cw, std::uint16_t(0));
                    continue;
                }
                const std::uint16_t* sr = vdp2.sprite + y * 512;
                for (int x = 0; x < cw; ++x) {
                    const std::uint16_t w = sr[x];
                    d[x] = (w & 0x8000u) ? w
                           : w           ? (cram ? g_cram555[w & 0x7FFu] : std::uint16_t(w | 0x8000u))
                                         : std::uint16_t(0);
                }
            }
            g_prof_nbg_us += t1 - t0;
            g_prof_comp_us += sceKernelGetSystemTimeWide() - t1;
        }
        for (int y = 0; y < ch && !gpu_comp; ++y) {
            const RotationLine& rl = g_rbg0.rot[std::min(y, kRotationLines - 1)];
            const std::uint16_t* srow = vdp2.sprite + y * 512;
            bool any_empty = sprite_prio == 0;
            if (!any_empty) {  // any zero dot in the row, two dots per load (cw is even, rows are 4-byte aligned)
                const std::uint32_t* s32 = reinterpret_cast<const std::uint32_t*>(srow);
                for (int x = 0; x < cw / 2 && !any_empty; ++x) {
                    const std::uint32_t v = s32[x];
                    any_empty = ((v - 0x00010001u) & ~v & 0x80008000u) != 0;
                }
            }
            const std::uint64_t pt0 = sceKernelGetSystemTimeWide();
            for (int j = 0; j < nl_count; ++j) nl[j] = &g_lcache[order[j]][std::min(y, 255) * 512];
            for (int j = 0; j < nl_count; ++j)
                if ((j < above || any_empty) && !g_lvalid[order[j]][std::min(y, 255)]) {
                    static std::uint8_t vis[512];
                    const Nbg& L = g_nbg[order[j]];
                    const int vn = L.window_mask(y, cw, vis);
                    if (vn == 0) {
                        std::fill(nl[j], nl[j] + cw, std::uint16_t(0));
                    } else {
                        L.line(y, cw, nl[j]);
                        if (vn > 0)
                            for (int x = 0; x < cw; ++x)
                                if (!vis[x]) nl[j][x] = 0;
                    }
                    g_lvalid[order[j]][std::min(y, 255)] = 1;
                }
            const std::uint64_t pt1 = sceKernelGetSystemTimeWide();
            g_prof_nbg_us += pt1 - pt0;
            std::uint16_t* dst = &g_vdp1_tex[y * 512];
            const bool rbg_on = g_rbg0.on;
            int n_empty = 0, n_rbg = 0;
            for (int x = 0; x < cw; ++x) {
                std::uint16_t c = 0;
                for (int j = 0; j < above && !c; ++j) c = nl[j][x];
                if (!c) {
                    const std::uint16_t w = sprite_prio ? srow[x] : std::uint16_t(0);  // priority 0: sprites not shown
                    if (w & 0x8000u) {
                        c = w;
                    } else if (w) {
                        c = cram ? g_cram555[w & 0x7FFu] : std::uint16_t(w | 0x8000u);
                    } else {
                        ++n_empty;
                        for (int j = above; j < nl_count && !c; ++j) c = nl[j][x];
                        std::uint16_t d = 0;
                        if (!c && rbg_on &&
                            g_rbg0.dot(
                                std::int32_t(std::uint32_t(rl.x0) + std::uint32_t(x) * std::uint32_t(rl.dx)) >> 16,
                                std::int32_t(std::uint32_t(rl.y0) + std::uint32_t(x) * std::uint32_t(rl.dy)) >> 16, d))
                            c = d | 0x8000u, ++n_rbg;
                    }
                }
                dst[x] = c;
            }
            g_dbg_empty += n_empty, g_dbg_rbg += n_rbg;
            g_prof_comp_us += sceKernelGetSystemTimeWide() - pt1;
        }
        g_pg0 = sceKernelGetSystemTimeWide();
        if (!gpu_comp || !kGpuVdp1)
            sceKernelDcacheWritebackRange(g_vdp1_tex, sizeof(g_vdp1_tex));  // (unused otherwise)

        sceGuTexMode(GU_PSM_5551, 0, 0, GU_FALSE);
        sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
        sceGuEnable(GU_ALPHA_TEST);
        sceGuAlphaFunc(GU_GREATER, 0, 0xFF);

        int disp_w = 320, disp_h = 224;
        if (vdp2.regs) display_size(vdp2.regs, disp_w, disp_h);

        auto quad = [&](const std::uint16_t* tex, int filter) {  // a 512x256 layer texture stretched over the screen
            sceGuTexImage(0, 512, 256, 512, tex);
            sceGuTexFlush();
            sceGuTexFilter(filter, filter);
            auto* verts = static_cast<Vertex2D*>(sceGuGetMemory(2 * sizeof(Vertex2D)));
            verts[0] = {0.0f, static_cast<float>(g_crop_top), 0.0f, 0.0f, 0.0f};
            verts[1] = {static_cast<float>(disp_w), static_cast<float>(disp_h - g_crop_bottom),
                        static_cast<float>(kScreenWidth), static_cast<float>(kScreenHeight), 0.0f};
            sceGuDrawArray(GU_SPRITES, GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, nullptr, verts);
        };
        if (gpu_comp) {  // lowest priority first: layers under the sprite, the sprite, then the layers over it (alpha
                         // test = transparent)
            for (int j = nl_count - 1; j >= above; --j) {
                if (g_lgpu[order[j]]) nbg_gpu_draw(order[j]);
                else quad(g_lcache[order[j]], GU_NEAREST);
            }
            if (kGpuVdp1) {
                if (sprite_prio) v1_draw(disp_w, disp_h);
            } else {
                quad(g_vdp1_tex, GU_NEAREST);
            }
            for (int j = above - 1; j >= 0; --j) {
                if (g_lgpu[order[j]]) nbg_gpu_draw(order[j]);
                else quad(g_lcache[order[j]], GU_NEAREST);
            }
        } else {
            quad(g_vdp1_tex, GU_LINEAR);
        }
        sceGuDisable(GU_ALPHA_TEST);
    }

    sceGuFinish();  // no sync here: the GE draws while the CPU emulates the next field (psp_present)
    g_gu_pending = g_gu_drawing = true;
    if (g_pg0) g_prof_gu_us += sceKernelGetSystemTimeWide() - g_pg0, g_pg0 = 0;
}

// n >= 1 words of v, two per store once p is 4-byte aligned.
static inline void fill16(std::uint16_t* p, int n, std::uint16_t v) {
    if (reinterpret_cast<std::uintptr_t>(p) & 2u) *p++ = v, --n;
    const std::uint32_t w = std::uint32_t(v) | (std::uint32_t(v) << 16);
    for (; n >= 2; n -= 2, p += 2) __builtin_memcpy(__builtin_assume_aligned(p, 4), &w, 4);
    if (n > 0) *p = v;
}

void psp_rasterize_vdp1(const std::uint8_t* vram, std::uint16_t erase_word, const Vdp1State& start,
                        std::vector<std::uint16_t>& pixels) {
    if (!vram) return;
    if (pixels.size() != std::size_t(kVdp1FbWidth) * kVdp1FbHeight)
        pixels.assign(kVdp1FbWidth * kVdp1FbHeight, erase_word);
    if (kGpuVdp1) {
        v1_list(vram, erase_word, start);
        return;
    }
    const std::uint64_t tw = sceKernelGetSystemTimeWide();
    const Vdp1List list = walk_vdp1_list(vram, 20000, start);
    g_walk_us += sceKernelGetSystemTimeWide() - tw;
    std::uint16_t* fb = pixels.data();
    ProfLoop prof_loop;
    g_chunks += list.chunks.size();
    static std::vector<std::uint16_t> tx_tab;  // texel column of each step of the current line

    for (const Vdp1Chunk& ch : list.chunks) {
        if (ch.first_step != 0 && ch.first_step != kVdp1RectChunk) continue;  // read nothing for the skipped chunks
        const Vdp1Line& l = list.lines[ch.line];
        const Vdp1Prim& p = list.prims[l.prim];
        if (ch.first_step == kVdp1RectChunk) {
            ++g_rects;
            const int x0 = std::max<int>(l.x0, 0), x1 = std::min<int>(l.x1, kVdp1FbWidth - 1);
            const int y0 = std::max<int>(l.y0, 0), y1 = std::min<int>(l.y1, kVdp1FbHeight - 1);
            for (int y = y0; y <= y1; ++y)
                for (int x = x0; x <= x1; ++x) fb[y * kVdp1FbWidth + x] = std::uint16_t(p.colr);
            continue;
        }
        if (ch.first_step != 0) continue;  // a line's chunks cover all its steps: draw it whole at the first

        const bool textured = p.kind == 0u;
        if (textured && (p.tex_w == 0 || p.tex_h == 0)) continue;
        const std::uint32_t mode = (p.pmod >> 3) & 7u;
        int cx0 = std::max<int>(p.sys_clip[0], 0), cy0 = std::max<int>(p.sys_clip[1], 0);
        int cx1 = std::min<int>(p.sys_clip[2], kVdp1FbWidth - 1), cy1 = std::min<int>(p.sys_clip[3], kVdp1FbHeight - 1);
        const bool uc = (p.pmod >> 10) & 1u, uc_out = (p.pmod >> 9) & 1u, mesh = (p.pmod >> 8) & 1u;
        const bool shade = (p.pmod & 7u) == 4u;
        const int ux0 = p.user_clip[0], uy0 = p.user_clip[1], ux1 = p.user_clip[2], uy1 = p.user_clip[3];
        const bool uc_inside = uc && !uc_out;  // user clip "draw inside only" is just a smaller clip rectangle
        if (uc_inside)
            cx0 = std::max(cx0, ux0), cy0 = std::max(cy0, uy0), cx1 = std::min(cx1, ux1), cy1 = std::min(cy1, uy1);
        if (cx0 > cx1 || cy0 > cy1) continue;

        const int dx = l.x1 - l.x0, dy = l.y1 - l.y0;
        const int ax = std::abs(dx), ay = std::abs(dy);
        const int sx = dx >= 0 ? 1 : -1, sy = dy >= 0 ? 1 : -1;
        const bool major_x = ax >= ay;
        const int n = major_x ? ax : ay;
        const int a = n, b = major_x ? ay : ax;

        if (uc && !uc_out) {  // draws only inside the user clip: a line wholly outside draws nothing
            if (std::max<int>(l.x0, l.x1) + 1 < ux0 || std::min<int>(l.x0, l.x1) - 1 > ux1 ||
                std::max<int>(l.y0, l.y1) + 1 < uy0 || std::min<int>(l.y0, l.y1) - 1 > uy1)
                continue;
        }

        // Every dot of a line (extra dots included) lies inside the box of its end points: a box outside the clip draws
        // nothing.
        if (std::max<int>(l.x0, l.x1) < cx0 || std::min<int>(l.x0, l.x1) > cx1 || std::max<int>(l.y0, l.y1) < cy0 ||
            std::min<int>(l.y0, l.y1) > cy1)
            continue;

        // The common cases (no user clip, mesh or gouraud; flat, 16-bit or 256-colour dots) take a short path that
        // also leaves out the steps outside the system clip on the major axis.
        const bool simple = !(uc && uc_out) && !mesh && !shade;
        int s_lo = 0, s_hi = n;
        {
            const int o = major_x ? l.x0 : l.y0, sg = major_x ? sx : sy;
            const int lo = major_x ? cx0 : cy0, hi = major_x ? cx1 : cy1;
            const int a0 = sg > 0 ? lo - o : o - hi, a1 = sg > 0 ? hi - o : o - lo;
            s_lo = std::max(0, a0 - 1);  // (one step more each side: the extra dot of a step sits at the step before)
            s_hi = std::min(n, a1 + 1);
            if (s_lo > s_hi) continue;
        }
        ++g_lines;
        ProfLine prof_line{shade            ? 1
                           : mesh           ? 2
                           : (uc && uc_out) ? 3
                           : !textured      ? 7
                           : mode <= 1u     ? 4
                           : mode == 5u     ? 5
                                            : 6,
                           unsigned(s_hi - s_lo) + 1u};
        g_dots += unsigned(s_hi - s_lo) + 1u;

        static std::uint32_t tc_key[4] = {~0u, 0u, 0u,
                                          0u};  // (count, size, half, flip) of the table in tx_tab, if it is whole
        static int tc_lo = 1, tc_hi = 0;
        if (textured) {  // texel_of(i, count, size) for the steps drawn, without a division per dot
            const std::uint32_t count = std::uint32_t(n) + 1u;
            const bool half = ((p.pmod >> 12) & 1u) && count < p.tex_w;
            const std::uint32_t size = half ? p.tex_w / 2u : p.tex_w;
            const std::uint32_t fl = p.flip & 1u;
            const bool hit = tc_key[0] == count && tc_key[1] == size && tc_key[2] == std::uint32_t(half) &&
                             tc_key[3] == fl && tc_lo <= s_lo && s_hi <= tc_hi;
            if (!hit) {
                // Cheap enough: fill every step, so the next line with the same shape (a sprite's rows) reuses the
                // table.
                const bool whole = n <= 4 * (s_hi - s_lo) + 64;
                const int f_lo = whole ? 0 : s_lo, f_hi = whole ? n : s_hi;
                const int i_lo = fl ? n - f_hi : f_lo;
                const int i_hi = fl ? n - f_lo : f_hi;
                tx_tab.resize(count);
                if (count >= size && n == 0) {
                    tx_tab[0] = 0;
                } else {
                    std::uint32_t den, num0, inc;
                    if (count >= size)
                        den = 2u * std::uint32_t(n), num0 = std::uint32_t(n) - 1u, inc = 2u * (size - 1u);
                    else den = 2u * count, num0 = size, inc = 2u * size;
                    const std::uint32_t num = num0 + inc * std::uint32_t(i_lo);
                    std::uint32_t q = num / den, r = num % den;
                    const std::uint32_t iq = inc / den, ir = inc % den;
                    for (int i = i_lo; i <= i_hi; ++i) {
                        tx_tab[std::size_t(fl ? n - i : i)] = std::uint16_t(half ? 2u * q : q);
                        q += iq, r += ir;
                        if (r >= den) r -= den, ++q;
                    }
                }
                if (whole)
                    tc_key[0] = count, tc_key[1] = size, tc_key[2] = std::uint32_t(half), tc_key[3] = fl, tc_lo = 0,
                    tc_hi = n;
                else tc_key[0] = ~0u;
            }
        }

        static std::vector<std::uint16_t> g_tab, ch_tab;  // gouraud word of each step of the current line
        if (shade) {
            const std::uint32_t cnt = std::uint32_t(n) + 1u;
            g_tab.assign(cnt, 0), ch_tab.resize(cnt);
            for (std::uint32_t c = 0; c < 15u; c += 5u) {
                const std::uint32_t ga = (l.g0 >> c) & 31u, gb = (l.g1 >> c) & 31u;
                if (gb >= ga) {
                    texel_ramp(ch_tab.data(), cnt, gb - ga + 1u, s_lo, s_hi);
                    for (int s = s_lo; s <= s_hi; ++s)
                        g_tab[std::size_t(s)] |= std::uint16_t((ga + ch_tab[std::size_t(s)]) << c);
                } else {
                    texel_ramp(ch_tab.data(), cnt, ga - gb + 1u, n - s_hi, n - s_lo);
                    for (int s = s_lo; s <= s_hi; ++s)
                        g_tab[std::size_t(s)] |= std::uint16_t((gb + ch_tab[std::size_t(n - s)]) << c);
                }
            }
        }

        // minor(s) = (2*b*s + a - 1) / (2*a), stepped with a running remainder from step s_lo.
        const int den = 2 * a, inc = 2 * b;
        int q = 0, r = 0, c_prev = 0;
        if (a > 0) {
            const int num = inc * s_lo + a - 1;
            q = num / den, r = num % den;
            c_prev = s_lo > 0 ? (inc * (s_lo - 1) + a - 1) / den : q;
        }
        const bool extra_dots = p.kind != 2u;
        auto body = [&](auto mx, auto&& emit) {
            constexpr bool MX = decltype(mx)::value;
            const int mj_step = MX ? sx : sy, mn_step = MX ? sy : sx;
            int mj =
                MX ? l.x0 + sx * s_lo : l.y0 + sy * s_lo;  // major / minor coordinate, stepped instead of multiplied
            int mn = MX ? l.y0 + sy * q : l.x0 + sx * q;
            const bool same = sx == sy;
            for (int s = s_lo; s <= s_hi; ++s) {
                if (s > s_lo) {
                    mj += mj_step;
                    r += inc;
                    if (r >= den) r -= den, ++q, mn += mn_step;
                }
                const int xn = MX ? mj : mn, yn = MX ? mn : mj;
                if (c_prev != q && s > 0 &&
                    extra_dots) {  // the extra dot, when the minor axis moves (one step behind the new dot)
                    if (same) emit(xn, yn - sy, s);
                    else emit(xn - sx, yn, s);
                }
                emit(xn, yn, s);
                c_prev = q;
            }
        };
        auto run = [&](auto&& emit) {
            if (major_x) body(std::true_type{}, emit);
            else body(std::false_type{}, emit);
        };

        const std::uint16_t* tx = tx_tab.data();
        const std::uint32_t srca = p.srca, colr_w = p.colr, colr_hi = p.colr & 0xfff0u, lut = p.colr * 8u;
        const bool direct4 = mode == 0u;
        const std::uint32_t spd = (p.pmod >> 6) & 1u, ecd = (p.pmod >> 7) & 1u;
        const std::uint32_t row = l.ty * p.tex_w;
        const unsigned wx = unsigned(cx1 - cx0), wy = unsigned(cy1 - cy0);
        // Textured dots, run by run: the steps between two moves of the minor axis lie on one row (or column), so each
        // run is clipped once and then walked with a pointer. Single dots (the extra dot of a diagonal) go through
        // emit1.
        auto walk_runs = [&](auto&& emit1, auto&& emit_run) {
            const int mj_step = major_x ? sx : sy, mn_step = major_x ? sy : sx;
            const bool same = sx == sy;
            int rr = r, qq = q, st = s_lo;
            int mn = major_x ? l.y0 + sy * qq : l.x0 + sx * qq;
            bool first = true;
            while (st <= s_hi) {
                if (!first) rr += inc - den, ++qq, mn += mn_step;
                const int k = inc > 0 ? (den - 1 - rr) / inc : s_hi - st;
                const int e = std::min(s_hi, st + k);
                const int mj0 = (major_x ? l.x0 : l.y0) + mj_step * st;
                if (extra_dots && st > 0 && (!first || c_prev != qq)) {
                    const int xn = major_x ? mj0 : mn, yn = major_x ? mn : mj0;
                    if (same) emit1(xn, yn - sy, st);
                    else emit1(xn - sx, yn, st);
                }
                emit_run(st, e, mn, mj0);
                rr += inc * (e - st);
                st = e + 1, first = false;
            }
        };
        auto draw_run = [&](int s0, int s1, int mn, int mj0, auto&& dot) {
            int sa = s0, sb = s1;
            if (major_x) {
                if (unsigned(mn - cy0) > wy) return;
                if (sx > 0) sa = std::max(sa, s0 + (cx0 - mj0)), sb = std::min(sb, s0 + (cx1 - mj0));
                else sa = std::max(sa, s0 - (cx1 - mj0)), sb = std::min(sb, s0 - (cx0 - mj0));
                if (sa > sb) return;
                std::uint16_t* pp = fb + mn * kVdp1FbWidth + (mj0 + sx * (sa - s0));
                for (int t = sa; t <= sb; ++t, pp += sx) dot(pp, t);
            } else {
                if (unsigned(mn - cx0) > wx) return;
                if (sy > 0) sa = std::max(sa, s0 + (cy0 - mj0)), sb = std::min(sb, s0 + (cy1 - mj0));
                else sa = std::max(sa, s0 - (cy1 - mj0)), sb = std::min(sb, s0 - (cy0 - mj0));
                if (sa > sb) return;
                std::uint16_t* pp = fb + (mj0 + sy * (sa - s0)) * kVdp1FbWidth + mn;
                const int step = sy * kVdp1FbWidth;
                for (int t = sa; t <= sb; ++t, pp += step) dot(pp, t);
            }
        };
        auto tex_path = [&](auto&& dot_fn) {
            walk_runs(
                [&](int x, int y, int st) {
                    if (unsigned(x - cx0) > wx || unsigned(y - cy0) > wy) return;
                    dot_fn(fb + y * kVdp1FbWidth + x, st);
                },
                [&](int s0, int s1, int mn, int mj0) { draw_run(s0, s1, mn, mj0, dot_fn); });
        };
        if (simple && !textured) {
            const std::uint16_t colr = std::uint16_t(colr_w);
            // Flat dots: the steps between two moves of the minor axis lie on one row (or column): fill them in one go.
            const int mj_step = major_x ? sx : sy, mn_step = major_x ? sy : sx;
            const bool same = sx == sy;
            int rr = r, s = s_lo;
            int mn = major_x ? l.y0 + sy * q : l.x0 + sx * q;  // minor coordinate of the current run
            bool first = true;
            while (s <= s_hi) {
                if (!first)
                    rr += inc - den, ++q,
                        mn += mn_step;  // the minor axis moves at the start of every run but the first
                const int k = inc > 0 ? (den - 1 - rr) / inc : s_hi - s;
                const int e = std::min(s_hi, s + k);
                const int mj0 = (major_x ? l.x0 : l.y0) + mj_step * s;
                const int mj1 = mj0 + mj_step * (e - s);
                const int xn = major_x ? mj0 : mn, yn = major_x ? mn : mj0;
                if (extra_dots && s > 0 &&
                    (!first || c_prev != q)) {  // the extra dot, one step behind the first dot of the run
                    const int ex = same ? xn : xn - sx, ey = same ? yn - sy : yn;
                    if (unsigned(ex - cx0) <= wx && unsigned(ey - cy0) <= wy) fb[ey * kVdp1FbWidth + ex] = colr;
                }
                if (major_x) {
                    if (unsigned(mn - cy0) <= wy) {
                        const int lo = std::max(std::min(mj0, mj1), cx0), hi = std::min(std::max(mj0, mj1), cx1);
                        if (lo <= hi) fill16(fb + mn * kVdp1FbWidth + lo, hi - lo + 1, colr);
                    }
                } else if (unsigned(mn - cx0) <= wx) {
                    const int lo = std::max(std::min(mj0, mj1), cy0), hi = std::min(std::max(mj0, mj1), cy1);
                    std::uint16_t* pp = fb + lo * kVdp1FbWidth + mn;
                    for (int y = lo; y <= hi; ++y, pp += kVdp1FbWidth) *pp = colr;
                }
                rr += inc * (e - s);
                s = e + 1, first = false;
            }
        } else if (simple && mode == 5u) {
            tex_path([&](std::uint16_t* pp, int st) {
                const std::uint32_t o = (srca + (row + tx[st]) * 2u) & 0x7fffeu;
                const std::uint32_t c = (std::uint32_t(vram[o]) << 8) | vram[o + 1];
                if ((c == 0x7fffu && !ecd) || (!(c & 0x8000u) && !spd)) return;
                *pp = std::uint16_t(c);
            });
        } else if (simple && mode <= 1u) {  // 4-bit dots: direct colour or a 16-entry lookup table in VRAM
            tex_path([&](std::uint16_t* pp, int st) {
                const std::uint32_t i = row + tx[st];
                const std::uint32_t b = vram[(srca + i / 2u) & 0x7ffffu];
                const std::uint32_t dot = (i & 1u) ? (b & 15u) : (b >> 4);
                if ((dot == 15u && !ecd) || (dot == 0u && !spd)) return;
                *pp = direct4 ? std::uint16_t(colr_hi | dot) : std::uint16_t(vr16(vram, lut + dot * 2u));
            });
        } else if (simple) {  // modes 2-4: 6, 7 or 8 bits of a colour bank
            const std::uint32_t mask = mode == 2u ? 0x3fu : mode == 3u ? 0x7fu : 0xffu;
            const std::uint32_t bank = p.colr & ~mask & 0xffffu;
            tex_path([&](std::uint16_t* pp, int st) {
                const std::uint32_t dot = vram[(srca + row + tx[st]) & 0x7ffffu];
                if ((dot == 255u && !ecd) || (dot == 0u && !spd)) return;
                *pp = std::uint16_t(bank | (dot & mask));
            });
        } else {
            run([&](int x, int y, int s) {
                if (x < cx0 || x > cx1 || y < cy0 || y > cy1) return;
                if (uc) {
                    const bool inside = x >= ux0 && y >= uy0 && x <= ux1 && y <= uy1;
                    if (uc_out == inside) return;
                }
                if (mesh && ((x ^ y) & 1)) return;
                std::uint32_t word = p.colr;
                if (textured) {
                    if (!vdp1_texel(p, vram, tx[s], l.ty, word)) return;
                }
                if (shade && (word & 0x8000u)) word = vdp1_shade(word, g_tab[std::size_t(s)]);
                fb[y * kVdp1FbWidth + x] = std::uint16_t(word);
            });
        }
    }
}

}  // namespace spe::gfx
#endif
