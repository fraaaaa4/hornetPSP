// app/pace.h against a clock of its own: a race's steps, pictures and fields with given costs, as main_psp.cpp paces them. Prints
// pictures shown a second and the race's speed for each case, and fails where they are not what they should be.
#include <cmath>
#include <cstdio>
#include <functional>

#include "app/pace.h"

namespace {
constexpr float kField = 16683.0f, kGe = 6500.0f;
struct Case {
    const char* name;
    std::function<float(float)> step, draw;  // us, by the second of the race
    float host;
    float least_fps, most_fps, least_speed;
    int most_holes;  // pictures that came a field late at the screen, in 60 s
};
bool run(const Case& c) {
    hornet::Pace pace;
    double t = 0, deadline = 0, shown_at = -1, pictures = 0, first = 0;
    long fields = 0, holes = 0, last_vblank = 0;
    float slept = 0, busy = 0;
    const auto field = [&] {  // main_psp.cpp's on_field: waits for the field's time, then its own work
        deadline += kField;
        const float s = t < deadline ? float(deadline - t) : 0;
        t += s, slept = s, ++fields;
        t += c.host, busy = c.host;
        pace.field(slept, busy);
    };
    const auto late = [&] { return t > deadline ? float(t - deadline) : 0.0f; };
    const auto picture = [&](int shown_fields, float draw) {
        t += draw, pace.picture(draw);
        const long due = fields + shown_fields;
        field();
        // The GE has it from here on; it is seen from the first blank after it is done.
        const long blank = long(std::ceil((t + kGe) / kField));
        if (shown_at >= 0 && blank - last_vblank > shown_fields + 0 && blank > last_vblank + 1) holes += blank - last_vblank > shown_fields;
        last_vblank = blank, shown_at = blank * kField, ++pictures;
        while (fields < due) field();
    };
    field();
    first = t;
    while (fields < 3600) {
        const float s = float(t / 1e6), D = c.draw(s);
        t += c.step(s);
        const int fps = pace.choose(60, late());
        if (fps == 60) {
            picture(1, D);
            if (pace.more(60, late())) picture(1, D), picture(1, D);
            else picture(2, D);
        } else if (fps == 30) {
            picture(2, D);
            t += c.step(s);
            if (pace.more(30, late())) picture(2, D), picture(2, D);
            else picture(4, D);
        } else {
            picture(3, D);
        }
    }
    const double sec = (t - first) / 1e6, fps = pictures / sec, speed = 100.0 * double(fields) * kField / (t - first);
    const bool ok = fps >= c.least_fps && fps <= c.most_fps && speed >= c.least_speed && holes <= c.most_holes;
    std::printf("%-34s %5.1f pictures a second, speed %5.1f %%, %3ld late  %s\n", c.name, fps, speed, holes, ok ? "ok" : "WRONG");
    return ok;
}
}  // namespace

int main() {
    const auto k = [](float v) { return [v](float) { return v; }; };
    const Case cases[] = {
        {"light", k(4000), k(8000), 2000, 58, 61, 99, 20},
        {"just fits", k(4500), k(12000), 2000, 55, 61, 99, 60},
        {"too much for 60", k(5000), k(15500), 2000, 28, 45, 98, 400},
        {"far too much for 60", k(6000), k(20000), 2500, 27, 34, 98, 700},
        {"heavy for a second every ten", k(4000), [](float s) { return std::fmod(s, 10.0f) < 1 ? 17000.0f : 9000.0f; }, 2000, 45, 61, 98, 200},
        {"one slow picture a second", k(4000), [](float s) { return std::fmod(s, 1.0f) < 0.05f ? 22000.0f : 9000.0f; }, 2000, 50, 61, 98, 120},
        {"too much for 30", k(9000), k(36000), 3000, 15, 22, 90, 400}  // (main_psp.cpp leaves pictures out then: not here),
    };
    bool ok = true;
    for (const Case& c : cases) ok &= run(c);
    return ok ? 0 : 1;
}
