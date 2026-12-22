// The PSP's buttons as the Saturn's standard pad (no PSP headers here, so that a PC test can run it).
#pragma once
#include <cstdint>

namespace hornet {

struct PadMap {
    // sceCtrl's bits
    static constexpr std::uint32_t kSelect = 1, kStart = 8, kUp = 0x10, kRight = 0x20, kDown = 0x40, kLeft = 0x80,
                                   kL = 0x100, kR = 0x200, kTriangle = 0x1000, kCircle = 0x2000, kCross = 0x4000,
                                   kSquare = 0x8000;
    // the Saturn's (machine.h): Right Left Down Up Start A C B, R X Y Z L
    static constexpr std::uint16_t sRight = 1u << 15, sLeft = 1u << 14, sDown = 1u << 13, sUp = 1u << 12,
                                   sStart = 1u << 11, sA = 1u << 10, sC = 1u << 9, sB = 1u << 8, sR = 1u << 7,
                                   sXYZ = 7u << 4, sL = 1u << 3;

    bool pedals = false;      // L held at the start: L brakes, R accelerates, Square / Circle shift down / up
    bool leave_race = false;  // set once when Triangle is pressed in the pause (the game's side clears it: game.h)
    bool switch_rate = false; // set once when Circle is pressed in the pause: 20 or 30 pictures a second
    bool switch_pedals = false;  // set once when Cross is pressed in the pause (the pedals have changed)
    bool switch_numbers = false;  // set once when Select is pressed: the numbers over the picture
    int to_menu = 0;          // fields left to get from the pause through the title to the mode select
    std::uint32_t before = 0;
    // The race's buttons as the game's key assignment has them (0x06081888..8e; TYPE A: the pad's Down is the next gear
    // up).
    struct Keys {
        std::uint16_t gear_up = sDown, gear_down = sUp, gas = sC, brake = sB;
    } keys;
    void assign(std::uint16_t up, std::uint16_t down, std::uint16_t gas, std::uint16_t brake) {
        keys = {};
        if (up && down)
            keys.gear_up = up, keys.gear_down = down;  // (none: the four gear buttons of another assignment)
        if (gas && brake) keys.gas = gas, keys.brake = brake;
    }

    // Driving: the race's intro, start, race, goal and pit stop. (Not the pause, 0x12 and 0x13, nor any menu.)
    static bool driving(std::uint32_t scene) {
        return (scene >= 0x0f && scene <= 0x11) || scene == 0x14 || scene == 0x15 || scene == 0x1c || scene == 0x1d;
    }

    // One field's pad. Daytona's TYPE A: C accelerates, B brakes, Up / Down shift, L / R step the view; in the menus A,
    // C and Start confirm and B goes back.
    std::uint16_t field(std::uint32_t b, int analog_x, std::uint32_t scene) {
        const std::uint32_t pressed = b & ~before;
        before = b;
        std::uint16_t s = 0;
        const auto on = [&](std::uint32_t psp, std::uint16_t sat) { if (b & psp) s = std::uint16_t(s | sat); };
        if (pressed & kSelect) switch_numbers = true;
        if (scene == 0x13 && !to_menu && (pressed & kTriangle)) leave_race = true, to_menu = 900;
        if (scene == 0x13 && !to_menu && (pressed & kCircle)) switch_rate = true;
        if (scene == 0x13 && !to_menu && (pressed & kCross)) pedals = !pedals, switch_pedals = true;
        if (to_menu) {  // the title, then its Start pressed for the player (on and off: it reads the press's edge)
            --to_menu;
            if (scene == 5 && (to_menu / 12) % 2) return sStart;
            if (scene == 6 || scene == 7) to_menu = 0;
            return 0;
        }
        on(kRight, sRight), on(kLeft, sLeft), on(kDown, sDown), on(kUp, sUp), on(kStart, sStart);
        // The nub presses Left / Right, as the PC port's default steering.
        if (analog_x < -40) s |= sLeft;
        else if (analog_x > 40) s |= sRight;
        if (scene == 0x13) {  // the pause: Square is the pad's X + Y + Z (restart, or skip the replay)
            on(kSquare, sXYZ);
            return s;
        }
        on(kTriangle, sR);  // the next view; after the last the first again (game.h: g_view_round)
        if (driving(scene)) {
            if (pedals) on(kR, keys.gas), on(kL, keys.brake), on(kCircle, keys.gear_up), on(kSquare, keys.gear_down);
            else
                on(kCross, keys.gas), on(kSquare, keys.brake), on(kR, keys.gear_up), on(kL, keys.gear_down),
                    on(kCircle, sA);
        } else {
            on(kCross, sC), on(kSquare, sB), on(kCircle, sA), on(kR, sUp), on(kL, sDown);
        }
        return s;
    }
};

}  // namespace hornet
