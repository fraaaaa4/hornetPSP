// Whether the race may be drawn at 30 pictures a second now (game/smooth.h), from the time the last fields left over (no PSP
// headers: a PC test runs it). At once out of it when the time runs short; back when there is room for the third picture, with a
// longer wait each time it did not last.
#pragma once
#include <algorithm>

namespace hornet {

struct SmoothTime {
    bool on = true;
    int wait = 0, waits = 0, good = 0, bad = 0, refused = 0;  // steps
    float slept[6] = {5000, 5000, 5000, 5000, 5000, 5000};
    int at = 0;
    float draw_us = 9000;  // one picture's drawing, averaged

    void field(float sleep_us) { slept[at] = sleep_us, at = (at + 1) % 6; }
    float slack() const {
        float s = 0;
        for (const float v : slept) s += v;
        return s;
    }
    void picture(float us) { draw_us += (us - draw_us) * 0.125f; }

    // Before a pair of steps (or a single one while it is off): `late_us`: the time since the last field should have ended. The
    // step has run by then, so its own time is in it: only several fields are late.
    bool pair(float late_us) {
        if (wait > 0) --wait;
        if (on) {
            bad = late_us > 40000.0f || slack() < 800.0f ? bad + 1 : 0;
            if (late_us > 60000.0f || bad >= 3 || refused >= 4) {  // (steady at 20 looks better than 30 with holes)
                on = false, bad = good = refused = 0;
                wait = 40 << std::min(waits, 4), ++waits;  // 2, 4, 8, 16, 32 seconds
            } else if (++good > 300) {
                waits = 0;
            }
        } else if (wait == 0 && slack() > draw_us * 1.1f + 3000.0f) {
            on = true, bad = good = 0;
        }
        return on;
    }
    // Before a pair's extra picture: the two still to draw end within the four fields they are shown in, about.
    bool extra(float late_us) {
        const bool room = late_us + 2.0f * draw_us < 4 * 16683.0f + 6000.0f;
        refused = room ? 0 : refused + 1;
        return room;
    }
};

}  // namespace hornet
