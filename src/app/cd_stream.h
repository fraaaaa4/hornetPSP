// CD-DA sectors decoded ahead by a thread of their own (PSP): a hunk's FLAC decode and, above all, its wait for the
// memory stick no longer stop the field that needs it. The thread has its own ChdDisc: nothing is shared with the
// game's file reads. One producer (the thread, fill()), one consumer (the main thread, want() / take()).
#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>

namespace hornet {

class CdStream {
public:
    static constexpr std::uint32_t kSectors = 16;  // two hunks
    static constexpr std::uint32_t kNone = ~std::uint32_t(0);
    static constexpr int kWords = 2 * 588;

    // Main thread: the sectors from `fad` on (below `end`) are wanted next.
    void want(std::uint32_t fad, std::uint32_t end) {
        end_.store(end, std::memory_order_relaxed);
        want_.store(fad, std::memory_order_release);
    }
    // Main thread: sector `fad` when it is ready. (Checked again after the copy: the thread may still be filling for a
    // position before a seek.)
    bool take(std::uint32_t fad, std::int16_t* pcm) const {
        const Slot& s = slots_[fad % kSectors];
        if (s.fad.load(std::memory_order_acquire) != fad) return false;
        std::memcpy(pcm, s.pcm, sizeof s.pcm);
        std::atomic_thread_fence(std::memory_order_acquire);
        return s.fad.load(std::memory_order_relaxed) == fad;
    }
    // The thread: decodes at most one missing sector; false when there is nothing to do. read(fad, pcm) decodes one.
    template <class Read>
    bool fill(Read&& read) {
        const std::uint32_t from = want_.load(std::memory_order_acquire), end = end_.load(std::memory_order_relaxed);
        if (from == kNone) return false;
        for (std::uint32_t f = from; f < from + kSectors && f < end; ++f) {
            Slot& s = slots_[f % kSectors];
            if (s.fad.load(std::memory_order_relaxed) == f) continue;
            s.fad.store(kNone, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_release);
            read(f, s.pcm);
            s.fad.store(f, std::memory_order_release);
            return true;
        }
        return false;
    }

private:
    struct Slot {
        std::atomic<std::uint32_t> fad{kNone};
        std::int16_t pcm[kWords];
    };
    Slot slots_[kSectors];
    std::atomic<std::uint32_t> want_{kNone}, end_{0};
};

}  // namespace hornet
