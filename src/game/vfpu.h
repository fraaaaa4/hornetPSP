// The PSP's vector unit for the polygon writers: the projection with its screen tests, and the back-face test, four at
// a time. The camera-space corners stay the game's own integers (16.16); only what is drawn comes out of here. Before
// the first use the unit is tried against the same in C: should it answer anything else, the writers' integer walks go
// on as before.
#pragma once

#include <cstdint>

namespace spe::game::vec {

// Where a projected corner is: beyond an edge of the screen's clip box, at or behind the near depth, out of the
// writers' range.
enum : std::int32_t { kLeft = 1, kRight = 2, kTop = 4, kBottom = 8, kNear = 16, kRange = 32 };

struct Points {  // the constants of a projection: kept as long as the near depth and the lower limit are the same
    alignas(16) float k[40];
    std::int32_t near = 0, y_max = -1;
    void set(std::int32_t near_depth, std::int32_t max_y);
};

// True: the vector unit is there and passed its trial. (Tried once.)
bool ready();
inline int g_state = 0;  // 0 not tried, 1 in use, -1 not to be used
inline bool g_off = false;

// in: camera x y z and 0x10000, 16.16; out: screen x, y (rounded down as the game's), the bits above, -. n corners;
// both arrays are read and written up to a multiple of four.
void points(const std::int32_t* in, std::int32_t* out, int n, const Points& p);
// list: a camera corner (as in points) and a record that begins with its normal (big-endian 16.16), n pairs, room for a
// multiple of four; rows: the matrix's three rows. out: over 0 when the record faces the camera.
void face(const void** list, float* out, int n, const std::int32_t* rows);

}  // namespace spe::game::vec
