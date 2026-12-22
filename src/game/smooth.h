// 30 pictures a second from the race's own 20 steps (the PSP's): two steps (six fields) give three pictures, two fields each,
// the ones between the steps drawn with the cars and the camera between their last two poses. The race's logic, its times and
// its feel are the original's: nothing is stepped more often, only drawn. What is shown is up to a third of a step older.
//
//   step 1: one picture, 2/3 of the way from step 0 to step 1
//   step 2: two pictures, 1/3 of the way from step 1 to step 2, then step 2 itself
#pragma once

#include <cstdint>

namespace spe::game::smooth {

inline bool g_wanted = false;                // the host's switch
enum Ask { kPair, kExtra };                  // is there time for a pair of steps drawn this way; for the second step's first picture
inline bool (*g_time)(Ask what) = nullptr;   // the host's answer (null: always)
inline void (*g_begin)() = nullptr;          // a picture's drawing starts
inline bool g_running = false;               // the last steps were drawn this way

// The race's step has run, its view too: how many pictures it draws now (1 or 2). Around each: picture(i), the drawing with its
// frame end; at last end(), which puts the step's own poses back.
int begin();
void picture(int i);
void end();

}  // namespace spe::game::smooth
