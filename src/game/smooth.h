// 30 or 60 pictures a second from the race's own 20 steps (the PSP's; the attract race, the intro, the goal and the ending
// too): the pictures between two steps are drawn with the cars and the camera between their last two poses. The race's logic,
// its times and its feel are the original's: nothing is stepped more often, only drawn. What is shown is up to a third (at 60: two thirds) of a step older.
//
// 30: two steps (six fields) give three pictures, two fields each
//   step 1: one picture, 2/3 of the way from step 0 to step 1
//   step 2: two pictures, 1/3 of the way from step 1 to step 2, then step 2 itself
// 60: every step gives three pictures, a field each, at 1/3, 2/3 and the step itself
#pragma once

#include <cstdint>

namespace spe::game::smooth {

inline int g_fps = 20;                       // the host's choice: 20, 30 or 60 at the most
inline int g_now = 20;                       // what the last step was drawn at
// Before a step's pictures: how many a second there is time for (20, 30 or 60, at most g_fps). Before each further picture of
// a step: 0 to leave it out. Null: always all.
inline int (*g_time)(int fps, int picture) = nullptr;
inline void (*g_begin)() = nullptr;          // a picture's drawing starts

// Which camera the step's view is from: the one behind the car (0x0600bb94) or a table's (0x060055bc).
enum Camera { kBehind, kKeys };

// A step has run, its view too: draws its pictures now (1 to 3), each with `draw`, the drawing with its frame end. The camera's
// matrix is set before each; the step's own poses are back at the end.
int begin(Camera camera);
bool picture(int i);
void end();
template <class F>
void pictures(Camera camera, F&& draw) {
    const int n = begin(camera);
    for (int i = 0; i < n; ++i)
        if (picture(i)) draw();
    end();
}
// The scene that runs has pictures between its steps, and fewer than asked for.
bool behind();

}  // namespace spe::game::smooth
