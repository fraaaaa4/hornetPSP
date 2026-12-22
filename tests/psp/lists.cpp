// The renderer with random lists: all the commands the game's screens use, jumps and odd values included. Only for
// comparing two versions, the pictures show nothing.
//
//   lists seed out.raw       24 pictures of 480 x 272, 3 bytes a dot, one after the other
#include <random>

#include "soft_gu.h"

#include "gfx/fade_tag.h"

using namespace spe;

int main(int argc, char** argv) {
    if (argc < 3) return std::fprintf(stderr, "lists seed out.raw\n"), 2;
    sat::Memory& m = new_machine();
    std::mt19937 r(std::atoi(argv[1]));
    const auto pick = [&r](int a, int b) { return a + int(r() % unsigned(b - a + 1)); };
    const auto w = [&m](int at, int v) { m.w16(0x25c00000 + at, v); };
    static Screen screen;
    for (u8& c : screen.colours) c = r();
    FILE* out = std::fopen(argv[2], "wb");
    if (!out) return 1;
    for (int picture = 0; picture < 24; picture++) {
        const int width = pick(0, 3) ? 1 : 0, height = pick(0, 5) ? 0 : 0x10;
        screen.reg(0, 0x8000 | width | height);
        if (picture % 3 == 0)  // new textures now and then: the renderer keeps those it knows
            for (int at = 0x20000; at < 0x30000; at += 2) w(at, pick(0, 3) ? r() : 0);
        const int commands = pick(5, 60);
        for (int i = 0; i < commands; i++) {
            const int at = i * 32;
            static const int kinds[] = {0, 0, 1, 1, 2, 2, 2, 2, 4, 4, 5, 6, 8, 9, 10, 2, 2, 2};
            int kind = kinds[pick(0, 17)];
            if (i < 3) kind = i == 0 ? 9 : i == 1 ? 10 : 8;  // the screen, its middle, the window
            int control = kind | pick(0, 3) << 4;            // (mirrored)
            if (kind == 1 && pick(0, 1)) control |= pick(5, 15) << 8;
            if (pick(0, 20) == 0) control |= 0x4000;  // skipped
            if (pick(0, 25) == 0 && i < commands - 3) control |= 0x1000;
            w(at, control), w(at + 2, control & 0x3000 ? (i + pick(1, 3)) * 4 : 0);
            const int colours = pick(0, 5), effect = pick(0, 3) << 6;
            const int window = pick(0, 3) == 0 ? 0x400 : 0, inside = pick(0, 9) == 0 ? 0x200 : 0;
            w(at + 4, colours << 3 | effect | window | inside);
            w(at + 6, colours == 1 ? 0x4000 + pick(0, 20) * 4 : pick(0, 0xffff));
            w(at + 8, (0x20000 + pick(0, 0x7000)) / 8 & ~3);
            const int tex_w = pick(1, 8), tex_h = pick(1, 48);
            w(at + 10, tex_w << 8 | tex_h);

            const int x = pick(-200, 200), y = pick(-140, 140), wide = pick(1, 150), high = pick(1, 90);
            const auto bent = [&pick] { return pick(0, 2) ? pick(-20, 20) : 0; };
            int p[8] = {x + bent(),        y + bent(),        x + wide + bent(), y + bent(),
                        x + wide + bent(), y + high + bent(), x + bent(),        y + high + bent()};
            if (kind == 1 && (control & 0xf00)) p[2] = wide, p[3] = high;
            if (kind == 8) p[0] = pick(0, 100), p[1] = pick(0, 80), p[4] = pick(200, 351), p[5] = pick(120, 223);
            if (kind == 9) p[4] = i ? pick(250, 351) : 351, p[5] = i ? pick(150, 223) : 223;
            if (kind == 10) p[0] = pick(150, 200), p[1] = pick(100, 130);
            for (int k = 0; k < 8; k++) w(at + 12 + 2 * k, p[k] & 0x1fff);
            w(at + 28, 0), w(at + 30, 0);
            if (pick(0, 3) == 0 && (kind == 2 || kind == 4))
                gfx::fade_put(m.vdp1_vram.data() + at, (r() & 0xfffff) | gfx::kFadeValid);
        }
        for (int i = 0; i < 3; i++) w((commands + i) * 32, 0x8000);  // the end, also for jumps past it
        const int erase = pick(0, 2) ? 0 : pick(0x8000, 0xffff);
        screen.show(m, erase);
        std::printf("%d: %d strips, %ld line ends %.2f\n", picture, soft::strips, soft::lines, soft::line_sum);
        soft::save(out);
    }
    return std::fclose(out);
}
