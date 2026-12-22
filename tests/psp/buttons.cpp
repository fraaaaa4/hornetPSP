// The buttons: what the PSP's become on the Saturn's pad, and the views, which one button has to go through.
//
//   buttons       prints what is wrong, and "buttons: all right" if nothing is
#include "soft_gu.h"

#include "app/pad_map.h"
#include "game/functions.h"
#include "game/game.h"

using namespace spe::game;
using hornet::PadMap;

static int wrong = 0;
static void check(bool ok, const char* what) {
    if (!ok) std::printf("WRONG: %s\n", what), wrong++;
}

// Presses Triangle `n` times in the race; the views it shows, as digits.
static std::string views(spe::sat::Memory& m, int start, int n) {
    PadMap pad;
    m.w32(0x06063e20, start);
    std::string seen;
    u16 held = 0;
    for (int field = 0; field < 4 * n; field++) {
        const u16 now = pad.field(field % 4 < 2 ? PadMap::kTriangle : 0, 0, 0x11);
        f_0600c3a8(now & ~held);
        held = now;
        if (field % 4 == 3) seen += char('0' + m.r32(0x06063e20));
    }
    return seen;
}

int main() {
    spe::sat::Memory& m = new_machine();
    constexpr u32 kIn = 0x0607865e, kOut = 0x06078660, kLast = 0x06078662, kFirstDirect = 0x06078656;
    m.w8(0x06078635, 1), m.w8(kLast, 3);

    g_view_round = true;
    m.w16(kIn, PadMap::sL), m.w16(kOut, PadMap::sR);
    check(views(m, 2, 6) == "301230", "Triangle goes through all four views and starts again (R steps out)");
    m.w16(kIn, PadMap::sR), m.w16(kOut, PadMap::sL);
    check(views(m, 2, 6) == "103210", "the same when the game's assignment has R step in");
    m.w16(kIn, 0x8000), m.w16(kOut, 0);
    for (int i = 0; i < 4; i++) m.w16(kFirstDirect + 2 * i, 1 << (4 + i));
    check(views(m, 0, 5) == "12301", "the same with a button for each view");
    m.w16(kIn, PadMap::sL), m.w16(kOut, PadMap::sR), m.w8(0x06083255, 1);
    check(views(m, 0, 4) == "2302", "in the Saturn mode view 1 is left out");
    m.w8(0x06083255, 0);
    m.w16(kIn, 0x10), m.w16(kOut, 0x20);
    check(views(m, 2, 3) == "222", "R is not a view button: nothing happens");
    g_view_round = false;
    m.w16(kIn, PadMap::sL), m.w16(kOut, PadMap::sR);
    check(views(m, 2, 3) == "333", "without the switch it is the original: it stops at the last view");

    PadMap pad;
    pad.field(PadMap::kSelect, 0, 0x11);
    check(pad.switch_numbers, "Select shows the numbers");
    pad = {};
    check(pad.field(PadMap::kCross | PadMap::kR, 0, 0x11) == (PadMap::sC | PadMap::sDown),
          "X accelerates, R is a gear");
    pad = {}, pad.pedals = true;
    check(pad.field(PadMap::kR | PadMap::kCircle, 0, 0x11) == (PadMap::sC | PadMap::sDown),
          "R accelerates, Circle is a gear");
    pad = {};
    pad.field(PadMap::kTriangle, 0, 0x13);
    check(pad.leave_race, "Triangle leaves the race from the pause");
    if (!wrong) std::puts("buttons: all right");
    return wrong;
}
