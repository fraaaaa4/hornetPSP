// PSP sceCtrl input backend: analog nub steering + Saturn pad mapping.
#ifdef HORNET_PSP
#include <pspctrl.h>
#include <cstdint>

namespace hornet::psp {

struct PadState {
    uint32_t buttons = 0;
    int8_t analog_x = 0;  // -128..127 (0 = center)
    int8_t analog_y = 0;
};

void init_input() {
    sceCtrlSetSamplingCycle(0);
    sceCtrlSetSamplingMode(PSP_CTRL_MODE_ANALOG);
}

PadState poll_input() {
    SceCtrlData pad{};
    sceCtrlPeekBufferPositive(&pad, 1);

    PadState state{};
    state.buttons = pad.Buttons;
    // Apply a small deadzone around center (128)
    int dx = static_cast<int>(pad.Lx) - 128;
    int dy = static_cast<int>(pad.Ly) - 128;
    if (dx > -16 && dx < 16) dx = 0;
    if (dy > -16 && dy < 16) dy = 0;
    state.analog_x = static_cast<int8_t>(dx);
    state.analog_y = static_cast<int8_t>(dy);
    return state;
}

}  // namespace hornet::psp
#endif
