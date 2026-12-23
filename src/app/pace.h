// How many pictures of the race there is time for: 60 a second where they fit, else a steady 30, at worst the game's own 20
// (game/smooth.h). No PSP headers: tests/psp/pace.cpp runs it against a clock of its own.
//
// At 60 a step of the race (three fields) shows three pictures; where the third would come too late one is left out, and
// when that happens again and again it goes down to 30 and stays there for a while: a steady 30 looks better than 60 with
// holes. It goes back up when the time left over at 30 is enough for the pictures that would come on top.
#pragma once
#include <algorithm>

#include "app/smooth_time.h"

namespace hornet {

struct Pace {
    static constexpr float kField = 16683.0f;
    static constexpr float kHidden = 6000.0f;  // a picture this late is still shown at its own field (renderer_psp.cpp, show_thread)

    SmoothTime smooth;     // between 30 and 20
    bool sixty = true;
    float draw_us = 9000;  // a picture's drawing: up at once, down slowly
    float host_us = 2500;  // a field's share of everything else (sound, music, pads)
    int wait = 0, waits = 0, thin = 0, steps = 0, good = 0;

    void reset(bool on) { *this = Pace{}, sixty = on; }
    void field(float sleep_us, float busy_us) {
        smooth.field(sleep_us);
        host_us += (busy_us - host_us) * 0.0625f;
    }
    void picture(float us) {
        smooth.picture(us);
        draw_us += (us - draw_us) * (us > draw_us ? 0.5f : 0.0625f);
    }
    // Before a step's pictures (`late_us`: since the field began; the step itself has run): 60, 30 or 20 a second, at most `most`.
    int choose(int most, float late_us) {
        if (most < 60) return sixty = false, wait = 0, smooth.pair(late_us) ? 30 : 20;
        if (sixty) {
            const bool full = late_us + 3 * draw_us + 2 * host_us < 3 * kField + kHidden;
            thin += full ? 0 : 1;
            if (++steps >= 20) {  // (a second)
                if (thin <= 2 && ++good >= 5) waits = 0;
                steps = 0, thin = 0;
            }
            if (thin >= 12 || late_us > 3 * kField) {
                sixty = false, wait = 20 << std::min(waits, 4), ++waits;  // 1, 2, 4, 8, 16 seconds
                steps = thin = good = 0;
                const float d = smooth.draw_us;
                smooth = SmoothTime{}, smooth.draw_us = d;
            }
        } else if (wait > 0) {
            --wait;
        } else if (smooth.on && smooth.slack() > 3.2f * draw_us + 2500.0f) {  // (six fields: three pictures more)
            sixty = true, steps = thin = good = 0;
        }
        if (sixty) return 60;
        return smooth.pair(late_us) ? 30 : 20;
    }
    // Before a further picture of the step. At 60: the second of three; the last always comes.
    bool more(int fps, float late_us) {
        if (fps == 60) return late_us + 2 * draw_us + host_us < 2 * kField + kHidden;
        return smooth.extra(late_us);
    }
};

}  // namespace hornet
