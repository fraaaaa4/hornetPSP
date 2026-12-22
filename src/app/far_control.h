// How far the course is drawn, from the time the last pictures left over (no PSP headers: a PC test runs it).
//
// Its edge is a fade, so it may move while driving, slowly out and quickly in. A spin or a hard turn swings the view
// onto parts of the course that cost far more than the ones the limit had settled on: it comes in at once then, before
// the time runs out, and waits two seconds before it goes out again.
#pragma once
#include <algorithm>
#include <cstdint>

namespace hornet {

struct FarControl {
    float far = 144;
    int hold = 0;                  // fields before it may go out again
    float slept[6] = {};           // the last six fields' idle time, us: two whole steps of the race
    int at = 0;
    std::int32_t yaw = 0;
    bool yaw_known = false;

    // Once a field. `sleep_us`: this field's idle time; `spare_us`: its average; `left_out`: a picture was left out;
    // `view_yaw`: the camera's heading (16 bits a turn); `spinning`: the player's car spins or crashes; `squeeze`: the
    // time is wanted for something else (30 pictures a second).
    float field(float sleep_us, float spare_us, bool left_out, std::int32_t view_yaw, bool spinning, float lo, float hi,
                bool squeeze = false) {
        slept[at] = sleep_us, at = (at + 1) % 6;
        float slack = 0;
        for (const float s : slept) slack += s;
        const int turn = std::int16_t(std::uint16_t(view_yaw - yaw));
        const bool swing = yaw_known && (turn > 0x280 || turn < -0x280);  // 3.5 degrees in a field
        yaw = view_yaw, yaw_known = true;
        float step = 0;
        if (spinning || swing) step = 10, hold = 120;
        if (squeeze) step = std::max(step, 1.0f), hold = std::max(hold, 60);
        if (left_out || slack < 3000.0f) step = std::max(step, 8.0f), hold = std::max(hold, 60);
        else if (slack < 9000.0f) step = std::max(step, 2.0f), hold = std::max(hold, 30);
        if (step > 0) far -= step;
        else if (hold > 0) --hold;
        else if (spare_us > 5500.0f) far += 0.25f;
        return far = std::clamp(far, lo, hi);
    }
};

}  // namespace hornet
