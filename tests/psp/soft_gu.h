// A small stand-in for the PSP's graphics chip: it draws the renderer's list into `fb`, slowly and simply. Good for
// comparing two versions of the code; not exact to the dot against a real PSP.
#pragma once
#include <pspgu.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "gfx/renderer.h"
#include "gfx/vdp1_list.h"
#include "sat/machine.h"

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;

namespace spe::gfx {
void psp_render_frame(const Vdp2View&, const Vdp1View&);
void psp_rasterize_vdp1(const u8*, u16, const Vdp1State&, std::vector<u16>&);
void display_size(const u8* regs, int& w, int& h) {
    static const int ws[4] = {320, 352, 640, 704}, hs[4] = {224, 240, 256, 256};
    const int mode = regs[0] << 8 | regs[1];
    w = ws[mode & 3], h = hs[mode >> 4 & 3];
}
}  // namespace spe::gfx
namespace spe::core {
void crash(const std::string& text) {
    std::printf("CRASH %s\n", text.c_str());
    std::exit(3);
}
}  // namespace spe::core

u8 g_vram[0x200000];  // the chip's own memory (renderer_psp.cpp writes there)
namespace soft {

float fb[272][480][3];
int strips, faded;  // drawn since the last reset
double line_sum;    // lines are not drawn, only added up
long lines;

struct Corner {
    float u, v;
    u32 colour;
    float x, y, z;
};
struct {
    int scissor[4];
    bool texture = true, blend = false, modulate = false;
    int format, width, height, stride;
    bool blocks;  // the dots in blocks of 16 bytes by 8 lines
    const void* dots;
    u16 palette[256];
    u32 colour = 0xffffffff;  // for corners that carry none
    int vertex_type;
    unsigned base;
    const u8* corners;  // goes on by itself after each draw
} ge;
u8 list_memory[1 << 20];
int list_used;

// The colour of a texture's dot, as the PSP's RGBA 5551; the top bit clear: nothing there.
u16 texel(int u, int v) {
    const auto at = std::uint32_t(reinterpret_cast<std::uintptr_t>(ge.dots)) - 0x04000000u;
    const auto* bytes = at < sizeof g_vram ? g_vram + at : static_cast<const u8*>(ge.dots);
    if (ge.blocks) {
        const int bits = ge.format == GU_PSM_T4 ? 4 : 8, x = u * bits / 8;
        const u8 b = bytes[(v & ~7) * (ge.stride * bits / 8) + (x & ~15) * 8 + (v & 7) * 16 + (x & 15)];
        return ge.palette[bits == 8 ? b : u & 1 ? b >> 4 : b & 15];
    }
    if (ge.format == GU_PSM_T4) {
        const u8 two = bytes[v * ge.stride / 2 + u / 2];
        return ge.palette[u & 1 ? two >> 4 : two & 15];
    }
    if (ge.format == GU_PSM_T8) return ge.palette[bytes[v * ge.stride + u]];
    return static_cast<const u16*>(ge.dots)[v * ge.stride + u];
}

void triangle(const Corner& a, const Corner& b, const Corner& c) {
    const float area = (b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y);
    if (std::fabs(area) < 1e-6) return;
    const int* s = ge.scissor;
    const int x0 = std::max<int>(s[0], std::floor(std::min({a.x, b.x, c.x})));
    const int x1 = std::min<int>(s[0] + s[2] - 1, std::ceil(std::max({a.x, b.x, c.x})));
    const int y0 = std::max<int>(s[1], std::floor(std::min({a.y, b.y, c.y})));
    const int y1 = std::min<int>(s[1] + s[3] - 1, std::ceil(std::max({a.y, b.y, c.y})));
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++) {
            const float px = x + .5f, py = y + .5f;
            const float w1 = ((px - a.x) * (c.y - a.y) - (c.x - a.x) * (py - a.y)) / area;
            const float w2 = ((b.x - a.x) * (py - a.y) - (px - a.x) * (b.y - a.y)) / area;
            const float w0 = 1 - w1 - w2;
            if (w0 < 0 || w1 < 0 || w2 < 0) continue;
            float alpha = ((a.colour >> 24) * w0 + (b.colour >> 24) * w1 + (c.colour >> 24) * w2) / 255.f;
            float rgb[3] = {float(a.colour & 255), float(a.colour >> 8 & 255), float(a.colour >> 16 & 255)};
            if (ge.texture) {
                const int u = std::clamp<int>(a.u * w0 + b.u * w1 + c.u * w2, 0, ge.width - 1);
                const int v = std::clamp<int>(a.v * w0 + b.v * w1 + c.v * w2, 0, ge.height - 1);
                const u16 t = texel(u, v);
                if (!(t & 0x8000)) continue;
                rgb[0] = (t & 31) * 8.2f, rgb[1] = (t >> 5 & 31) * 8.2f, rgb[2] = (t >> 10 & 31) * 8.2f;
                if (!ge.modulate) alpha = 1;
            }
            if (!ge.blend) alpha = 1;
            for (int k = 0; k < 3; k++) fb[y][x][k] += (rgb[k] - fb[y][x][k]) * alpha;
        }
}

void draw(int shape, int vertex_type, int count, const u8* from) {
    static std::vector<Corner> v;
    v.resize(count);
    const auto number = [&from] {
        float f;
        std::memcpy(&f, from, 4);
        from += 4;
        return f;
    };
    for (Corner& t : v) {
        t = {0, 0, ge.colour, 0, 0, 0};
        if ((vertex_type & 3) == 3) t.u = number(), t.v = number();
        if (vertex_type & 7 << 2) std::memcpy(&t.colour, from, 4), from += 4;
        if ((vertex_type >> 7 & 3) != 3) std::fprintf(stderr, "vertex type %x\n", vertex_type), std::exit(4);
        t.x = number(), t.y = number(), t.z = number();
    }
    ge.corners = from;
    if (std::getenv("NODRAW")) return;
    if (shape == GU_LINES)
        for (const Corner& t : v)
            line_sum += t.x * 3 + t.y * 7 + (ge.texture ? 0 : (t.colour & 0xffffff)) * 1e-3, lines++;
    if (shape != GU_TRIANGLE_STRIP) return;
    strips++, faded += ge.blend;
    for (int i = 0; i + 2 < count; i++) triangle(v[i], v[i + 1], v[i + 2]);
}

void new_picture() { list_used = 0, strips = faded = 0, line_sum = 0, lines = 0; }

void save(FILE* f) {
    for (auto& row : fb)
        for (auto& dot : row)
            for (float c : dot) std::fputc(std::clamp<int>(c, 0, 255), f);
}
bool save_ppm(const char* name) {
    FILE* f = std::fopen(name, "wb");
    if (!f) return false;
    std::fprintf(f, "P6 480 272 255\n");
    save(f);
    return std::fclose(f) == 0;
}

}  // namespace soft

std::uint64_t sceKernelGetSystemTimeWide() { return 0; }
void sceKernelDcacheWritebackRange(const void*, unsigned) {}
void sceKernelDcacheWritebackInvalidateRange(const void*, unsigned) {}
static void ge_switch(int what, bool on) {
    if (what == GU_TEXTURE_2D) soft::ge.texture = on;
    if (what == GU_BLEND) soft::ge.blend = on;
}
void sceGuEnable(int what) { ge_switch(what, true); }
void sceGuDisable(int what) { ge_switch(what, false); }
void sceGuScissor(int x, int y, int w, int h) {
    int* s = soft::ge.scissor;
    s[0] = x, s[1] = y, s[2] = w, s[3] = h;
}
void sceGuShadeModel(int) {}
void sceGuTexFunc(int f, int) { soft::ge.modulate = f == GU_TFX_MODULATE; }
void sceGuBlendFunc(int, int, int, unsigned, unsigned) {}
void sceGuTexMode(int format, int, int, int blocks) { soft::ge.format = format, soft::ge.blocks = blocks != 0; }
void sceGuTexImage(int, int w, int h, int stride, const void* dots) {
    soft::ge.width = w, soft::ge.height = h, soft::ge.stride = stride, soft::ge.dots = dots;
}
void sceGuClutMode(unsigned, unsigned, unsigned, unsigned) {}
void sceGuClutLoad(int eights, const void* p) { std::memcpy(soft::ge.palette, p, eights * 16); }
void sceGuClearColor(unsigned c) {
    for (auto& row : soft::fb)
        for (auto& dot : row) dot[0] = c & 255, dot[1] = c >> 8 & 255, dot[2] = c >> 16 & 255;
}
void* sceGuGetMemory(int n) {
    void* p = soft::list_memory + soft::list_used;
    soft::list_used += (n + 15) & ~15;
    return p;
}
void sceGuDrawArray(int shape, int vertex_type, int count, const void*, const void* corners) {
    soft::draw(shape, vertex_type, count, static_cast<const u8*>(corners));
}
// The chip's own commands, by their numbers. Addresses have 28 bits, so the program must not be position independent.
void sceGuSendCommandi(int command, int a) {
    auto& ge = soft::ge;
    if (command == 0x12)
        ge.vertex_type = a;
    else if (command == 0x10)
        ge.base = a;
    else if (command == 0x01)
        ge.corners = reinterpret_cast<u8*>(std::uintptr_t((ge.base & 0xf0000u) << 8 | unsigned(a)));
    else if (command == 0x55)
        ge.colour = (ge.colour & 0xff000000) | (a & 0xffffff);
    else if (command == 0x58)
        ge.colour = (ge.colour & 0xffffff) | u32(a) << 24;
    else if (command == 0x04)
        soft::draw(a >> 16 & 0xff, ge.vertex_type, a & 0xffff, ge.corners);
}

// The Saturn, empty.
inline spe::sat::Memory& new_machine() {
    static spe::sat::Memory m;
    alignas(64) static char machine[sizeof(spe::sat::Machine)];
    spe::sat::g_machine_ptr = reinterpret_cast<spe::sat::Machine*>(machine);
    spe::sat::g_machine_ptr->display_gen = 1;
    return m;
}

// The second graphics chip as in a race: its registers, memory and colours, with only the sprite layer in use.
struct Screen {
    std::vector<u8> regs = std::vector<u8>(0x120), vram = std::vector<u8>(0x80000), colours = std::vector<u8>(0x1000);
    std::vector<u16> sprite;
    void reg(int at, int value) { regs[at] = value >> 8, regs[at + 1] = value; }
    Screen() {
        reg(0x00, 0x8001), reg(0xf0, 0x0404), reg(0xac, 0), reg(0xae, 0x100);
        vram[0x200] = 0x80 | 28 << 2 | 20 >> 3, vram[0x201] = (20 & 7) << 5 | 14;  // the sky's colour
    }
    // Runs the list in the first chip's memory and draws the picture.
    void show(spe::sat::Memory& m, u16 erase = 0) {
        spe::gfx::Vdp1State state{};
        state.sys_clip_x = 351, state.sys_clip_y = 223;
        soft::new_picture();
        spe::gfx::psp_rasterize_vdp1(m.vdp1_vram.data(), erase, state, sprite);
        spe::gfx::Vdp2View view;
        view.regs = regs.data(), view.vram = vram.data(), view.cram = colours.data(), view.sprite = sprite.data();
        spe::gfx::psp_render_frame(view, spe::gfx::Vdp1View{});
    }
};
