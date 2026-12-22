#include "game/smooth.h"

#include <algorithm>
#include <array>

#include "game/functions.h"
#include "game/rate.h"

namespace spe::game {

void view_scroll();  // code_0600b.cpp: the scroll screens' offsets by the view's words

namespace smooth {
namespace {

constexpr std::uint32_t kCars = 40, kFirst = 0x06078900, kStride = 0x268;
struct Word {
    std::uint32_t at;
    bool angle;
};
// A car's place, its body's height, its angles, and the body's own turns in a spin or a crash.
constexpr std::array<Word, 11> kCarWords = {{{0x10, false}, {0x14, false}, {0x18, false}, {0x1b4, false}, {0x1c, true}, {0x20, true},
                                            {0x24, true}, {0x1d8, true}, {0x1cc, true}, {0x1d0, true}, {0x1c8, true}}};
// The camera: its place, its angles, its distance, the screens' heights, and the player's car's lean in the view.
constexpr std::array<Word, 10> kViewWords = {{{0x06063ef8, false}, {0x06063efc, false}, {0x06063f00, false}, {0x06063eec, true},
                                             {0x06063ef0, true}, {0x06063ef4, true}, {0x06063e24, false}, {0x06063e28, false},
                                             {0x06063e2c, false}, {0x06078668, false}}};
constexpr std::int32_t kJump = 32 << 16;  // farther than this in one step it was put there, not driven: no way between

struct Poses {
    std::array<std::int32_t, kViewWords.size()> view;
    std::array<std::array<std::int32_t, kCarWords.size()>, kCars> car;
};
Poses g_old, g_new;
std::uint32_t g_count = 0, g_old_count = 0, g_old_pass = 0;
bool g_have_old = false, g_moved = false;
bool g_second = false;  // the next step is a pair's second

struct Plan {
    int thirds, fields;  // where between the steps (3: the step itself); fields shown (0: the scene's own)
    bool still;          // no step's drawing-side counts move with it
};
std::array<Plan, 2> g_plan;
int g_pictures = 0;

void read(Poses& p) {
    for (std::size_t w = 0; w < kViewWords.size(); ++w) p.view[w] = G<int>(kViewWords[w].at).get();
    for (std::uint32_t i = 0; i < g_count; ++i)
        for (std::size_t w = 0; w < kCarWords.size(); ++w) p.car[i][w] = G<int>(kFirst + i * kStride + kCarWords[w].at).get();
}

std::int32_t between(std::int32_t from, std::int32_t to, int thirds, bool angle) {
    std::int32_t d = std::int32_t(std::uint32_t(to) - std::uint32_t(from));
    if (angle) d = std::int16_t(d);
    return std::int32_t(std::uint32_t(to) - std::uint32_t(d / 3 * (3 - thirds)));
}
bool jumped(std::int32_t a, std::int32_t b) {
    const std::int64_t d = std::int64_t(a) - b;
    return d > kJump || d < -kJump;
}

void write(int thirds) {
    // The camera's jump is a cut: everything as it is in the new step.
    const bool cut = thirds == 3 || jumped(g_old.view[0], g_new.view[0]) || jumped(g_old.view[2], g_new.view[2]);
    for (std::size_t w = 0; w < kViewWords.size(); ++w)
        G<int>(kViewWords[w].at) = cut ? g_new.view[w] : between(g_old.view[w], g_new.view[w], thirds, kViewWords[w].angle);
    for (std::uint32_t i = 0; i < g_count; ++i) {
        const auto& a = g_old.car[i];
        const auto& b = g_new.car[i];
        const bool put = cut || i >= g_old_count || jumped(a[0], b[0]) || jumped(a[2], b[2]);
        for (std::size_t w = 0; w < kCarWords.size(); ++w)
            G<int>(kFirst + i * kStride + kCarWords[w].at) = put ? b[w] : between(a[w], b[w], thirds, kCarWords[w].angle);
    }
}

}  // namespace

int begin() {
    const auto& r = rate::state();
    g_count = std::min<std::uint32_t>(G<uint>(0x0607ea98).get(), kCars);
    g_moved = false;
    g_pictures = 1;
    g_plan[0] = {3, 0, false};
    // Not while another scene is about to start (it may hold the picture), nor under a replay's own camera.
    const bool can = g_wanted && !r.one_field && G<uint>(0x0605ad10).get() == 0x11 && G<uint>(0x06082a30).get() == 0;
    const bool follows = g_have_old && r.passes == g_old_pass + 1;
    if (g_wanted) read(g_new);
    g_running = false;
    if (!can || !follows) {
        g_second = false;
    } else if (!g_second) {
        if (!g_time || g_time(kPair)) g_plan[0] = {2, 2, false}, g_second = true, g_running = true;
    } else {
        g_second = false, g_running = true;
        if (!g_time || g_time(kExtra)) g_plan[0] = {1, 2, true}, g_plan[1] = {3, 2, false}, g_pictures = 2;
        else g_plan[0] = {3, 4, false};
    }
    return g_pictures;
}

void picture(int i) {
    auto& r = rate::state();
    const Plan& p = g_plan[std::size_t(i)];
    r.still = p.still;
    r.picture_fields = std::uint8_t(p.fields);
    r.pad_keep = i > 0;  // (the buttons pressed during the first picture are the next step's too)
    if (p.thirds != 3 || g_moved) {
        write(p.thirds);
        view_scroll();
        g_moved = p.thirds != 3;
    }
    if (g_begin) g_begin();
}

void end() {
    auto& r = rate::state();
    r.still = false, r.picture_fields = 0, r.pad_keep = false;
    if (g_moved) write(3), g_moved = false;
    g_have_old = g_wanted;
    if (g_wanted) std::swap(g_old, g_new), g_old_count = g_count, g_old_pass = r.passes;
}

}  // namespace smooth
}  // namespace spe::game
