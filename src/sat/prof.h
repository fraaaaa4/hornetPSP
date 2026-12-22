// Where a field's time goes (the PSP's on-screen profile, main_psp.cpp): the time between two switches belongs to the
// part that was current. Off (g_switch null) a mark costs one load and a branch.
#pragma once

namespace spe::prof {

enum Part { kOther, kPlayer, kCars, kContact, kDrawCars, kDrawTrack, kFar, kBuild, kVdp1, kVdp2, kGeWait, kSound, kCd, kHost, kSleep, kText, kParts };

inline void (*g_switch)(int part) = nullptr;
inline int g_part = kOther;

class Mark {
public:
    explicit Mark(int part) : was_(g_part) { go(part); }
    ~Mark() { end(); }
    void end() {
        if (was_ >= 0) go(was_), was_ = -1;
    }
    Mark(const Mark&) = delete;
    Mark& operator=(const Mark&) = delete;

private:
    static void go(int part) {
        if (g_switch) g_switch(part);
        g_part = part;
    }
    int was_;
};

}  // namespace spe::prof
