#include "game/fine.h"

#include <cmath>

#include "game/functions.h"

namespace spe::game::fine {

namespace {
bool g_enabled = false;
int g_depth = 0;
constexpr double kTau = 6.283185307179586476925286766559;
}  // namespace

namespace {
// Quarter-wave table of round(sin(x) * 65536), x = i * tau / 65536, i = 0..16384: sincos is one lookup, not two
// software-double libm calls (the PSP's FPU is single precision). The other quadrants follow by symmetry.
std::int32_t g_q[16385];
bool g_q_ready = false;
void build_table() {
    for (int i = 0; i <= 16384; ++i) g_q[i] = std::int32_t(std::lround(std::sin(double(i) * (kTau / 65536.0)) * 65536.0));
    g_q_ready = true;
}
}  // namespace

void set_enabled(bool on) {
    g_enabled = on;
    if (on && !g_q_ready) build_table();
}
bool active() { return g_enabled && g_depth > 0; }

DrawScope::DrawScope() { ++g_depth; }
DrawScope::~DrawScope() { --g_depth; }

void sincos(std::int32_t a, std::int32_t& s, std::int32_t& c) {
    if (!g_q_ready) build_table();
    const std::uint32_t u = std::uint32_t(a) & 0xffffu, i = u & 0x3fffu;
    const std::int32_t lo = g_q[i], hi = g_q[16384 - i];
    switch (u >> 14) {
        case 0: s = lo, c = hi; break;
        case 1: s = hi, c = -lo; break;
        case 2: s = -lo, c = -hi; break;
        default: s = -hi, c = lo; break;
    }
}

void turn(std::int32_t a, std::uint32_t sin_at, std::uint32_t cos_at) {
    if (!active()) return;
    std::int32_t s, c;
    sincos(a, s, c);
    G<int>(sin_at) = s;
    G<int>(cos_at) = c;
}

std::int32_t angle(double a, double b) {
    return std::int32_t(std::int16_t(std::lroundf(std::atan2(float(a), float(b)) * float(65536.0 / kTau))));
}

}  // namespace spe::game::fine
