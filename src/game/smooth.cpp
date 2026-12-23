#include "game/smooth.h"

#include <algorithm>
#include <array>
#include <cstdlib>

#include "game/functions.h"
#include "game/rate.h"

namespace spe::game {

void view_scroll();  // code_0600b.cpp: the scroll screens' offsets by the view's words
void keys_view();    // code_06005.cpp: the table camera's matrix and scroll screen by its words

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
// The table camera: its eye, its angles, and the time it had.
constexpr std::array<Word, 5> kKeyWords = {{{0x06063df8, false}, {0x06063dfc, false}, {0x06063e00, false}, {0x06063eec, true},
                                           {0x06063ef0, true}}};
constexpr std::int32_t kJump = 32 << 16;  // farther than this in one step it was put there, not driven: no way between

struct Poses {
    std::array<std::int32_t, kViewWords.size()> view;
    Camera camera;
    std::uint32_t key;  // the table's entry the camera is at
    std::array<std::array<std::int32_t, kCarWords.size()>, kCars> car;
};
Poses g_poses[2];
int g_turn = 0;  // g_new's
#define g_new g_poses[g_turn]
#define g_old g_poses[g_turn ^ 1]
std::uint32_t g_count = 0, g_old_count = 0, g_old_pass = 0;
bool g_have_old = false, g_moved = false;
bool g_second = false;  // the next step is a pair's second
bool g_can = false;

struct Plan {
    int thirds, fields;  // where between the steps (3: the step itself); fields shown (0: the scene's own)
    bool still;          // no step's drawing-side counts move with it
};
std::array<Plan, 3> g_plan;
int g_pictures = 0;

std::size_t view_words(Camera c) { return c == kKeys ? kKeyWords.size() : kViewWords.size(); }
const Word& view_word(Camera c, std::size_t w) { return c == kKeys ? kKeyWords[w] : kViewWords[w]; }

void read(Poses& p, Camera camera) {
    p.key = G<uint>(0x06063e04);
    for (std::size_t w = 0; w < view_words(camera); ++w) p.view[w] = G<int>(view_word(camera, w).at).get();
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

// The camera's jump between the two steps is a cut: everything as it is in the new one.
bool camera_cuts() {
    const auto &a = g_old.view, &b = g_new.view;
    if (g_old.camera != g_new.camera) return true;
    if (g_new.camera == kBehind) return jumped(a[0], b[0]) || jumped(a[2], b[2]);
    // The table's: it cuts where an entry begins (or where it looked straight down and turned over).
    const auto turn = [](std::int32_t p, std::int32_t q) { return std::abs(int(std::int16_t(std::uint32_t(q) - std::uint32_t(p)))); };
    if (turn(a[4], b[4]) > 0x5000) return true;
    if (g_old.key == g_new.key) return false;
    const auto far = [](std::int32_t p, std::int32_t q) { return std::abs(std::int64_t(p) - q) > (8 << 16); };
    return far(a[0], b[0]) || far(a[1], b[1]) || far(a[2], b[2]) || turn(a[3], b[3]) > 0xc00 || turn(a[4], b[4]) > 0xc00;
}

void write(int thirds) {
    const bool cut = thirds == 3 || camera_cuts();
    for (std::size_t w = 0; w < view_words(g_new.camera); ++w) {
        const Word& at = view_word(g_new.camera, w);
        G<int>(at.at) = cut ? g_new.view[w] : between(g_old.view[w], g_new.view[w], thirds, at.angle);
    }
    for (std::uint32_t i = 0; i < g_count; ++i) {
        const auto& a = g_old.car[i];
        const auto& b = g_new.car[i];
        const bool put = cut || i >= g_old_count || jumped(a[0], b[0]) || jumped(a[2], b[2]);
        for (std::size_t w = 0; w < kCarWords.size(); ++w)
            G<int>(kFirst + i * kStride + kCarWords[w].at) = put ? b[w] : between(a[w], b[w], thirds, kCarWords[w].angle);
    }
}

}  // namespace

int begin(Camera camera) {
    const auto& r = rate::state();
    g_count = std::min<std::uint32_t>(G<uint>(0x0607ea98).get(), kCars);
    g_moved = false;
    g_pictures = 1;
    g_plan[0] = {3, 0, false};
    // Not while another scene is about to start (it may hold the picture), nor on the way into the pits.
    const bool wanted = g_fps > 20;
    const uint scene = G<uint>(0x0605ad10);
    const bool can = wanted && !r.one_field && scene == G<uint>(0x0607ebc0).get() && G<uint>(0x06082a30).get() == 0;
    const bool follows = g_have_old && r.passes == g_old_pass + 1;
    g_can = can;
    g_new.camera = camera;
    if (wanted) read(g_new, camera);
    if (!can || !follows) {
        g_second = false, g_now = 20;
    } else if (g_second) {
        g_second = false;
        if (!g_time || g_time(30, 1)) g_plan[0] = {1, 2, true}, g_plan[1] = {3, 2, false}, g_pictures = 2;
        else g_plan[0] = {3, 4, false};
    } else if (g_now = g_time ? std::min(g_time(g_fps, 0), g_fps) : g_fps; g_now == 60) {
        g_plan = {{{1, 1, true}, {2, 1, true}, {3, 1, false}}}, g_pictures = 3;
    } else if (g_now == 30) {
        g_plan[0] = {2, 2, false}, g_second = true;
    }
    return g_pictures;
}

bool picture(int i) {
    auto& r = rate::state();
    const Plan& p = g_plan[std::size_t(i)];
    if (g_now == 60 && i == 1 && g_time && !g_time(60, 1)) {  // short of time: this one's field goes to the last
        g_plan[2].fields = 2;
        return false;
    }
    r.still = p.still;
    r.picture_fields = std::uint8_t(p.fields);
    r.pad_keep = i > 0;  // (the buttons pressed during the first picture are the next step's too)
    if (p.thirds != 3 || g_moved) {
        write(p.thirds);
        if (g_new.camera == kBehind) view_scroll();
        g_moved = p.thirds != 3;
    }
    if (g_new.camera == kKeys && g_pictures > 1) keys_view();
    else if (g_new.camera == kBehind) f_060053ac(Ptr<int>(0x06063ef8), Ptr<int>(0x06063eec), G<uint>(0x06063e24));
    if (g_begin) g_begin();
    return true;
}

void end() {
    auto& r = rate::state();
    r.still = false, r.picture_fields = 0, r.pad_keep = false;
    if (g_moved) write(3), g_moved = false;
    g_have_old = g_fps > 20;
    if (g_have_old) g_turn ^= 1, g_old_count = g_count, g_old_pass = r.passes;
}

bool behind() { return g_can && g_now < g_fps && rate::state().passes - g_old_pass <= 2; }

}  // namespace smooth
}  // namespace spe::game
