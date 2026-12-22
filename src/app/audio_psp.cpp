// PSP sceAudio backend: 44.1 kHz stereo PCM output thread.
#ifdef HORNET_PSP
#include <pspaudio.h>
#include <pspkernel.h>
#include <atomic>
#include <cstdint>
#include <cstring>

#include "sat/machine.h"

namespace hornet::psp {

namespace {

constexpr int kSampleCount = 1024;  // samples per buffer (stereo)
std::atomic<bool> g_audio_running{false};
SceUID g_audio_thread = -1;
int g_audio_channel = -1;
alignas(64) int16_t g_audio_buf[2][kSampleCount * 2];

// The machine renders sound on the main thread (each field); the audio thread must not touch it, so the main
// thread moves the samples into this single-producer / single-consumer ring (frames of L, R).
constexpr std::uint32_t kRing = 1u << 15;  // frames, a power of two
alignas(64) int16_t g_ring[kRing * 2];
std::atomic<std::uint32_t> g_head{0}, g_tail{0};
std::atomic<std::uint32_t> g_pumped{0}, g_underruns{0}, g_blocks{0};

int audio_thread_func(SceSize /*args*/, void* /*argp*/) {
    int buf_idx = 0;
    while (g_audio_running.load(std::memory_order_relaxed)) {
        int16_t* out = g_audio_buf[buf_idx];
        const std::uint32_t tail = g_tail.load(std::memory_order_relaxed);
        const std::uint32_t avail = g_head.load(std::memory_order_acquire) - tail;
        if (avail >= std::uint32_t(kSampleCount)) {
            for (int i = 0; i < kSampleCount; ++i) {
                const std::uint32_t k = (tail + std::uint32_t(i)) & (kRing - 1u);
                out[2 * i] = g_ring[2 * k];
                out[2 * i + 1] = g_ring[2 * k + 1];
            }
            g_tail.store(tail + std::uint32_t(kSampleCount), std::memory_order_release);
        } else {
            g_underruns.fetch_add(1, std::memory_order_relaxed);
            std::memset(out, 0, sizeof(g_audio_buf[0]));  // not enough yet: silence for this block
        }
        g_blocks.fetch_add(1, std::memory_order_relaxed);
        sceAudioOutputBlocking(g_audio_channel, PSP_AUDIO_VOLUME_MAX, out);
        buf_idx ^= 1;
    }
    return 0;
}

}  // namespace

// Called by the main thread once a field: takes the field's rendered samples into the ring.
void audio_pump(spe::sat::Machine& m) {
    static int16_t tmp[2048 * 2];
    for (;;) {
        const std::uint32_t head = g_head.load(std::memory_order_relaxed);
        const std::uint32_t used = head - g_tail.load(std::memory_order_acquire);
        if (used >= kRing) {
            m.sound.take(tmp, 2048);
            return;
        }
        const std::uint32_t space = kRing - used;
        const std::size_t want = space < 2048u ? std::size_t(space) : 2048u;
        const std::size_t got = m.sound.take(tmp, want);
        if (got == 0) return;
        for (std::size_t i = 0; i < got; ++i) {
            const std::uint32_t k = (head + std::uint32_t(i)) & (kRing - 1u);
            g_ring[2 * k] = tmp[2 * i];
            g_ring[2 * k + 1] = tmp[2 * i + 1];
        }
        g_pumped.fetch_add(std::uint32_t(got), std::memory_order_relaxed);
        g_head.store(head + std::uint32_t(got), std::memory_order_release);
        if (got < want) return;
    }
}

void audio_stats(unsigned& pumped, unsigned& blocks, unsigned& underruns) {
    pumped = g_pumped.load(), blocks = g_blocks.load(), underruns = g_underruns.load();
}

bool init_audio() {
    g_audio_channel = sceAudioChReserve(PSP_AUDIO_NEXT_CHANNEL, kSampleCount, PSP_AUDIO_FORMAT_STEREO);
    if (g_audio_channel < 0) return false;

    g_audio_running.store(true, std::memory_order_release);
    g_audio_thread = sceKernelCreateThread("hornet_audio", audio_thread_func, 0x12, 0x10000, 0, nullptr);
    if (g_audio_thread < 0) {
        sceAudioChRelease(g_audio_channel);
        g_audio_channel = -1;
        return false;
    }
    sceKernelStartThread(g_audio_thread, 0, nullptr);
    return true;
}

void shutdown_audio() {
    g_audio_running.store(false, std::memory_order_release);
    if (g_audio_thread >= 0) {
        if (sceKernelGetThreadId() != g_audio_thread) {
            sceKernelWaitThreadEnd(g_audio_thread, nullptr);
            sceKernelDeleteThread(g_audio_thread);
        }
        g_audio_thread = -1;
    }
    if (g_audio_channel >= 0) {
        sceAudioChRelease(g_audio_channel);
        g_audio_channel = -1;
    }
}

}  // namespace hornet::psp
#endif
