// PSP entry point for Hornet (Daytona USA).
#ifdef HORNET_PSP
#include <pspkernel.h>
#include <pspdisplay.h>
#include <pspdebug.h>
#include <pspctrl.h>
#include <psppower.h>
#include <pspintrman.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <exception>
#include <memory>
#include <string>

#include "app/cd_stream.h"
#include "app/far_control.h"
#include "app/game_dir_psp.h"
#include "app/pad_map.h"
#include "app/pace.h"
#include "cd/chd_disc.h"
#include "snd/driver.h"
#include <span>
#include <cstring>
#include "cd/iso9660.h"
#include "game/game.h"
#include "game/lib.h"
#include "game/poly_writers.h"
#include "game/rate.h"
#include "game/smooth.h"
#include "gfx/renderer.h"
#include "sat/machine.h"
#include "game/vfpu.h"
#include "sat/prof.h"
#include "sat/devices.h"

PSP_MODULE_INFO("Hornet", 0, 1, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER | THREAD_ATTR_VFPU);
PSP_HEAP_SIZE_KB(-1024);  // Leave 1 MB for kernel/OS, use the rest

namespace spe::gfx {
void psp_init();
void psp_shutdown();
void psp_present();
extern void (*g_overlay)(std::uint32_t fb);
extern bool g_psp_fill;
void psp_render_frame(const Vdp2View& vdp2, const Vdp1View& vdp1);
void psp_debug_counts(int& empty, int& rbg, bool& on);
const char* psp_gfx_build();
void psp_raster_profile(char* out, std::size_t n);
void psp_nbg_report(char* out, std::size_t n);
bool psp_vdp1_gpu();
void psp_raster_stats(unsigned& walk_us, unsigned& dots, unsigned& lines, unsigned& rects);
void psp_rasterize_vdp1(const std::uint8_t* vram, std::uint16_t erase_word, const Vdp1State& start,
                        std::vector<std::uint16_t>& pixels);
}  // namespace spe::gfx

namespace spe::sat {
extern std::uint64_t g_psp_snd_us, g_psp_cd_us, g_psp_vdp1_us, g_psp_copy_us;
extern bool g_psp_vdp1_gpu;
}  // namespace spe::sat
namespace spe::snd {
extern bool g_psp_skip_render;
extern int g_psp_rate_div;
extern std::uint64_t g_psp_prof_us[4];
extern std::uint32_t g_psp_prof_n, g_psp_prof_act, g_psp_prof_dsp;
}  // namespace spe::snd
namespace spe::gfx { extern std::uint64_t g_prof_ge_wait_us, g_prof_nbg_us, g_prof_comp_us, g_prof_gu_us; }
namespace {
// Adaptive VDP1 frameskip: when a field takes longer than this, only one VDP1 list in kSkipN is rasterized and shown
// (the game logic itself still runs every field, so the game gets faster; the picture updates less often).
// g_deadline_us is where the last field should have ended, so a list on time is drawn up to one field after it. More
// than two fields after it the machine is a whole field behind: leave this list's picture out.
constexpr std::uint64_t kLateUs = 2 * 16683;
constexpr int kMaxSkips = 2;             // never more than this many pictures in a row
bool g_pass_decided = false;
volatile unsigned g_vblank_us = 0;       // the time of the display's last vertical blank (its interrupt)
void vblank_handler(int, void*) { g_vblank_us = sceKernelGetSystemTimeLow() | 1u; }
// The race at half the pictures: when it cannot draw every field, every second one, steadily, looks far better than an
// uneven mix. In when pictures were left out often, out when the time to spare covers the drawing.
bool g_half = false;
unsigned g_half_fields = 0;
float g_cost_drawn = 0, g_cost_out = 0;  // from the drawing pass to the field's end, us, averaged
std::uint64_t g_pass_us = 0, g_render_us = 0;
bool g_pass_drew = false;
int g_pass_skips = 0;
unsigned g_left_out = 0;  // pictures left out so far
int g_skips = 0, g_skip_age = 0;
spe::gfx::Vdp1State g_skip_start;    // the list left out, for when no other follows it (a still screen)
std::uint16_t g_skip_erase = 0;
#ifndef HORNET_PSP_TICK
#define HORNET_PSP_TICK 30  // the race logic's rate: 30 = the original (every third field, 20 Hz), 60 = every field
#endif
// The idle time of a field (its pacing sleep), averaged: what the field has to spare. The far course takes it (g_far),
// then the effects' full rate. The effects are never switched off: a machine that falls behind leaves pictures out
// instead.
float g_spare_us = 0;
float g_far = 144;  // the far course's limit in units (a course cell is 32; the game's own window ends at 128 to 192)
constexpr float kFarMin = 144, kFarMax = 224, kFarMax20 = 320, kFarMax60 = 200;  // (at 20 Hz a picture has three fields' time)
constexpr bool kSndEffects = false;
// true: no sound effects at all, only the disc's music. Saves 5 to 9 ms a field; for measuring.
constexpr bool kSndMusicOnly = false;
// true: writes ms0:/hornet_log.txt every 120 fields. Each write makes the game stutter: only for looking for errors.
constexpr bool kEnableFieldTrace = false;
std::uint64_t g_last_field_us = 0, g_avg_field_us = 0, g_snd_avg_us = 0, g_busy_avg_us = 0, g_prev_start_us = 0,
              g_last_sleep_us = 0, g_snd_cost_us = 2500, g_deadline_us = 0, g_wall0 = 0, g_sleep_us = 0,
              g_inside_us = 0;
bool g_skipped_now = false;
unsigned g_skipped_total = 0;
}  // namespace

// The profile (HORNET_PSP_PROFILE=1 in the build; no button turns it on): where a field's time goes, a line each 1800
// fields to ms0:/hornet_prof.txt.
namespace {
#ifndef HORNET_PSP_PROFILE
#define HORNET_PSP_PROFILE 0
#endif
constexpr bool g_prof = HORNET_PSP_PROFILE != 0;
struct Prof {
    std::uint64_t logic = 0, pass = 0, tail = 0, host = 0, wall0 = 0, t_field_end = 0, t_pass = 0, t_pass_end = 0;
    unsigned fields = 0, passes = 0, out = 0, pictures = 0;
} g_pr;
std::string g_prof_text;

// The race's drawing pass is about to run (game/rate.h). More than a field behind: leave the picture out, two in a row
// at most, so the race keeps its speed and the picture falls to 30 or 20 a second.
bool psp_want_draw() {
    const std::uint64_t now = sceKernelGetSystemTimeWide();
    if (g_prof) g_pr.logic += now - g_pr.t_field_end, g_pr.t_pass = now, ++g_pr.passes;
    g_pass_decided = true;
    g_pass_us = now;
    const bool late = g_deadline_us && now > g_deadline_us + 16683 && g_pass_skips < 2;
    if (late || (g_half && g_pass_skips == 0)) {  // (half: one left out after each one drawn)
        ++g_pass_skips, ++g_pr.out;
        if (late) ++g_left_out;
        return g_pass_drew = false;
    }
    g_pass_skips = 0;
    return g_pass_drew = true;
}
// 30 pictures a second: the game asks before it draws the race that way (game/smooth.h, pace.h).
hornet::Pace g_pace;
std::uint64_t g_picture_t0 = 0, g_picture_us = 0;  // the drawing pass that runs; its time, for the list it makes
float late_us() {
    const std::uint64_t now = sceKernelGetSystemTimeWide();
    return g_deadline_us && now > g_deadline_us ? float(now - g_deadline_us) : 0.0f;
}
int psp_smooth_time(int fps, int picture) {
    return picture == 0 ? g_pace.choose(fps, late_us()) : int(g_pace.more(fps, late_us()));
}
void psp_picture_begin() { g_picture_t0 = sceKernelGetSystemTimeWide(); }
void psp_draw_done() {
    if (g_picture_t0) g_picture_us = sceKernelGetSystemTimeWide() - g_picture_t0, g_picture_t0 = 0;
    if (g_prof && g_pr.t_pass)
        g_pr.t_pass_end = sceKernelGetSystemTimeWide(), g_pr.pass += g_pr.t_pass_end - g_pr.t_pass;
}
}  // namespace

// On the screen too, so that a photo of it is enough: every 60 fields' averages, over each frame as it is shown.
namespace {
unsigned g_shown = 0;
std::uint64_t g_part_us[spe::prof::kParts] = {}, g_part_t = 0;
char g_text[7][72] = {};
void prof_switch(int) {
    const std::uint64_t now = sceKernelGetSystemTimeWide();
    if (g_part_t) g_part_us[spe::prof::g_part] += now - g_part_t;
    g_part_t = now;
}
void prof_text(int scene) {
    static unsigned fields = 0;
    static std::uint64_t t0 = 0;
    const std::uint64_t now = sceKernelGetSystemTimeWide();
    if (++fields < 60) return;
    if (t0) {
        using namespace spe::prof;
        const auto ms = [](int p) { return float(g_part_us[p]) / 60000.0f; };
        const float sec = float(now - t0) * 1e-6f;
        std::snprintf(g_text[0], sizeof g_text[0], "speed %3d%%  fps %2d  far %d%s  vfpu %s  busy %2d%%  scene %02x",
                      int(100.1f / sec + 0.5f), int(float(g_shown) / sec + 0.5f), int(g_far), g_half ? " HALF" : "",
                      spe::game::vec::g_state > 0   ? "on"
                      : spe::game::vec::g_state < 0 ? "off"
                                                    : "-",
                      int(100.0f - float(g_part_us[kSleep] + g_part_us[kGeWait]) / float(now - t0) * 100.0f + 0.5f),
                      scene);
        std::snprintf(g_text[1], sizeof g_text[1], "logic: player %4.1f cars %4.1f contact %4.1f other %4.1f",
                      double(ms(kPlayer)), double(ms(kCars)), double(ms(kContact)), double(ms(kOther)));
        std::snprintf(g_text[2], sizeof g_text[2], "draw:  cars %4.1f track %4.1f far %4.1f list %4.1f",
                      double(ms(kDrawCars)), double(ms(kDrawTrack)), double(ms(kFar)), double(ms(kBuild)));
        std::snprintf(g_text[3], sizeof g_text[3], "video: vdp1 %4.1f vdp2 %4.1f gpu wait %4.1f", double(ms(kVdp1)),
                      double(ms(kVdp2)), double(ms(kGeWait)));
        std::snprintf(g_text[4], sizeof g_text[4], "audio: sound %4.1f cd %4.1f  host %4.1f  idle %4.1f  text %4.1f",
                      double(ms(kSound)), double(ms(kCd)), double(ms(kHost)), double(ms(kSleep)), double(ms(kText)));
    }
    t0 = now, fields = 0, g_shown = 0;
    for (auto& u : g_part_us) u = 0;
}
void prof_overlay(std::uint32_t fb) {  // (on the thread that shows the pictures)
    pspDebugScreenSetBase(reinterpret_cast<u32*>(0x44000000u + fb));
    for (int i = 0; i < 5; ++i) pspDebugScreenSetXY(0, i), pspDebugScreenPuts(g_text[i]);
}
bool g_numbers = false;
void numbers(bool on) {  // (Select, or the profile build)
    if (on == g_numbers) return;
    if (on) pspDebugScreenInitEx(reinterpret_cast<void*>(0x04000000u), PSP_DISPLAY_PIXEL_FORMAT_565, 0);
    for (auto& t : g_text) t[0] = 0;
    g_part_t = 0;
    spe::prof::g_switch = on ? prof_switch : nullptr, spe::gfx::g_overlay = on ? prof_overlay : nullptr;
    g_numbers = on;
}
}  // namespace

// CD-DA feeder (port of host_audio.cpp cd_field): queues the sectors the drive plays into the sound driver.
namespace {
std::uint32_t g_cd_cursor = 0;
bool g_cd_queued = false;

// One CD-DA sector as 588 stereo samples; silence when it is not an audio track's or cannot be read.
void cd_read_sector(const spe::sat::Machine& m, spe::cd::ChdDisc& disc, std::uint32_t fad, std::int16_t* pcm) {
    alignas(4) std::uint8_t raw[2352];
    bool ok = false;
    const std::uint8_t n = m.cd.track_at(fad);
    for (const spe::cd::Track& t : disc.tracks()) {
        if (t.number != n || !t.is_audio()) continue;
        const std::uint32_t first = m.cd.toc[n].start - t.stored_pregap();
        if (fad >= first && fad - first < t.frames)
            ok = disc.read_track_raw(t, fad - first, std::span<std::uint8_t, 2352>(raw));
        break;
    }
    if (ok) std::memcpy(pcm, raw, sizeof raw);  // (little-endian samples, as the PSP's)
    else std::memset(pcm, 0, sizeof raw);
}

hornet::CdStream g_cd_stream;
std::unique_ptr<spe::cd::ChdDisc> g_music_disc;  // the stream thread's own; null: sectors are read on the main thread
SceUID g_cd_sema = -1;
int cd_thread(SceSize, void*) {
    for (;;) {
        sceKernelWaitSema(g_cd_sema, 1, nullptr);
        while (g_cd_stream.fill([](std::uint32_t f, std::int16_t* pcm) {
            cd_read_sector(spe::sat::machine_ref(), *g_music_disc, f, pcm);
        })) {
        }
    }
    return 0;
}
void start_cd_stream(const char* path) {
    std::string error;
    g_music_disc = spe::cd::ChdDisc::open(path, error);  // (no memory for a second one: as before)
    if (!g_music_disc) return;
    g_cd_sema = sceKernelCreateSema("cd_stream", 0, 0, 1, nullptr);
    // Above the main thread (0x20), below the audio output: it mostly sleeps on the memory stick, and the game runs
    // then.
    const SceUID th = g_cd_sema >= 0 ? sceKernelCreateThread("cd_stream", cd_thread, 0x18, 0x20000, 0, nullptr) : -1;
    if (th < 0 || sceKernelStartThread(th, 0, nullptr) < 0) g_music_disc.reset();
}

void psp_cd_field(spe::sat::Machine& m, spe::cd::ChdDisc& disc) {
    constexpr std::uint32_t kAhead = spe::snd::Driver::kCddaAhead, kResync = 5;
    const auto& cd = m.cd;
    auto& d = m.sound;
    const bool playing = cd.state == 3;
    if (!playing || cd.fad + kResync < g_cd_cursor || cd.fad > g_cd_cursor + kResync) {
        if (d.cdda_queued() || g_cd_queued) { d.cdda_flush(); g_cd_queued = false; }
        g_cd_cursor = cd.fad;
        if (!playing) return;
    }
    static std::int16_t pcm[2 * 588];
    if (g_music_disc) g_cd_stream.want(g_cd_cursor, cd.play_end), sceKernelSignalSema(g_cd_sema, 1);
    while (g_cd_cursor < cd.fad + kAhead && g_cd_cursor < cd.play_end) {
        if (!g_music_disc) cd_read_sector(m, disc, g_cd_cursor, pcm);
        else if (!g_cd_stream.take(g_cd_cursor, pcm)) break;  // (not decoded yet: at the next field)
        d.cdda_push(pcm, 588);
        g_cd_queued = true;
        ++g_cd_cursor;
    }
}
}  // namespace

namespace hornet::psp {
bool init_audio();
void audio_pump(spe::sat::Machine& m);
void audio_stats(unsigned& pumped, unsigned& blocks, unsigned& underruns);
void shutdown_audio();
void init_input();
struct PadState {
    uint32_t buttons = 0;
    int8_t analog_x = 0;
    int8_t analog_y = 0;
};
PadState poll_input();
}  // namespace hornet::psp

namespace {

std::atomic<bool> g_running{true};

// The records and options (the game's backup memory): hornet.sav beside the EBOOT, written half a second after the
// game's last write to it, and when the player leaves with HOME.
hornet::PadMap g_pad;
std::string g_save_path;
int g_save_wait = 0;
void save_records() {
    g_save_wait = 0;
    std::vector<std::uint8_t> image;
    if (!spe::game::bup_save_internal(image) || !hornet::psp::write_file_safe(g_save_path, image))
        g_save_wait = 600;  // later again
}
// The player's choices in the pause: 20, 30 or 60 pictures a second, the pedals on Cross and Square or on L and R
// (hornet.cfg).
std::string g_choice_path;
void save_choice() {
    if (FILE* f = std::fopen(g_choice_path.c_str(), "w"))
        std::fprintf(f, "pictures=%d\npedals=%d\n", spe::game::smooth::g_fps, g_pad.pedals ? 1 : 0),
            std::fclose(f);
}
void load_choice(const std::string& dir) {
    g_choice_path = dir + "hornet.cfg";
    int fps = 60, pedals = 0;
    if (FILE* f = std::fopen(g_choice_path.c_str(), "r")) {
        char key[16] = {};
        if (std::fscanf(f, "%15[a-z]=%d pedals=%d", key, &fps, &pedals) < 2) fps = 60;
        if (!std::strcmp(key, "fps") && fps == 30) fps = 60;  // (an earlier version's file, whose most was 30)
        std::fclose(f);
    }
    spe::game::smooth::g_fps = fps == 20 || fps == 30 ? fps : 60;
    g_pace.reset(spe::game::smooth::g_fps == 60);
    if (pedals == 1) g_pad.pedals = true;  // (L held at the start turns them on too)
}
void load_records(const std::string& dir) {
    g_save_path = dir + "hornet.sav";
    for (const char* end : {"", ".new"}) {
        std::vector<std::uint8_t> image;
        std::string error;
        if (hornet::psp::read_file(g_save_path + end, image, 0x8000) && spe::game::bup_load_internal(image, error))
            break;
    }
    spe::game::bup_on_change([] { g_save_wait = 30; });
}

// Append-only trace on the memory stick (open/close each time so nothing is lost on exit).
std::uint64_t g_rast_us = 0, g_rend_us = 0, g_total_us = 0, g_prev_us = 0;
int g_rast_calls = 0, g_fields = 0;

bool g_quiet = false;  // stats window not logged (each log write stalls the field: open/flush on the memory stick)
void trace(const char* msg) {
    if constexpr (!kEnableFieldTrace) {
        (void)msg;
        return;
    }
    if (g_quiet) return;
    if (FILE* f = std::fopen("ms0:/hornet_log.txt", "a")) {
        std::fprintf(f, "%s\n", msg);
        std::fclose(f);
    }
}

int exit_callback(int /*arg1*/, int /*arg2*/, void* /*common*/) {
    trace("exit_callback (HOME / host close)");
    g_running.store(false, std::memory_order_release);
    return 0;
}

int callback_thread(SceSize /*args*/, void* /*argp*/) {
    int cbid = sceKernelCreateCallback("Exit Callback", exit_callback, nullptr);
    sceKernelRegisterExitCallback(cbid);
    sceKernelSleepThreadCB();
    return 0;
}

void setup_callbacks() {
    int thid = sceKernelCreateThread("update_thread", callback_thread, 0x11, 0xFA0, 0, nullptr);
    if (thid >= 0) {
        sceKernelStartThread(thid, 0, nullptr);
    }
}


// --- Crash / hang diagnostics (written to the trace file) ---
std::atomic<unsigned> g_beat_us{0};  // low 32 bits of the system time in us (no 64-bit atomics on MIPS32)
std::atomic<unsigned> g_beat_frame{0};

int watchdog_thread(SceSize, void*) {
    unsigned last_reported = ~0u;
    for (;;) {
        sceKernelDelayThread(1000000);
        const unsigned beat = g_beat_us.load();
        if (!beat) continue;
        const unsigned now = unsigned(sceKernelGetSystemTimeWide());
        const unsigned fr = g_beat_frame.load();
        if (now - beat > 3000000 && fr != last_reported) {
            char b[120];
            std::snprintf(b, sizeof b, "HANG: no on_field for %us (last frame %u) -> game stuck in a loop",
                          unsigned((now - beat) / 1000000), fr);
            trace(b);
            last_reported = fr;
        }
    }
    return 0;
}

void fatal_screen(const char* msg) {
    trace(msg);
    spe::gfx::psp_shutdown();
    pspDebugScreenInit();
    pspDebugScreenPrintf("Hornet PSP Error:\n%s\n\nPress HOME to exit.\n", msg);
    while (g_running.load(std::memory_order_relaxed)) {
        sceDisplayWaitVblankStart();
    }
}

}  // namespace

int main(int argc, char* argv[]) {
    {   // A sum without a result (an overflow, a 0/0) is no reason to stop the program: new threads trap them.
        unsigned fcr;
        __asm__ volatile("cfc1 %0, $31" : "=r"(fcr));
        fcr &= ~0x0003ff80u;
        __asm__ volatile("ctc1 %0, $31" : : "r"(fcr));
    }
    setup_callbacks();
    {
        const SceUID wd = sceKernelCreateThread("watchdog", watchdog_thread, 0x11, 0x4000, 0, nullptr);
        if (wd >= 0) sceKernelStartThread(wd, 0, nullptr);
    }
    scePowerSetClockFrequency(333, 333, 166);  // default is 222 MHz
    std::set_terminate([] {
        trace("std::terminate called");
        sceKernelExitGame();
    });
    trace("--- boot --- build " __DATE__ " " __TIME__);
    {
        char b[64];
        std::snprintf(b, sizeof b, "clock cpu=%d bus=%d MHz", scePowerGetCpuClockFrequency(),
                      scePowerGetBusClockFrequency());
        trace(b);
    }
#ifdef __OPTIMIZE__
    trace("app: optimized");
#else
    trace("app: NOT OPTIMIZED (-O0)");
#endif
    trace(spe::gfx::psp_gfx_build());
    pspDebugScreenInit();
    pspDebugScreenPrintf("Hornet PSP booting...\n");
    hornet::psp::init_input();
    const auto pedals_held = [] {
        if (hornet::psp::poll_input().buttons & PSP_CTRL_LTRIGGER) g_pad.pedals = true;
    };
    pedals_held();
    {
        const bool audio_ok = hornet::psp::init_audio();
        trace(audio_ok ? "audio init ok" : "audio init FAILED");
    }

    std::string error;
    pspDebugScreenPrintf("Opening daytona.chd...\n");
    std::string game_dir;
    const std::string disc_path = hornet::psp::find_disc(argc > 0 ? argv[0] : nullptr, game_dir);
    std::unique_ptr<spe::cd::ChdDisc> disc;
    if (disc_path.empty()) error = "daytona.chd not found.\nPut it in the same folder as EBOOT.PBP.";
    else disc = spe::cd::ChdDisc::open(disc_path, error);
    if (!disc) {
        fatal_screen(error.c_str());
        hornet::psp::shutdown_audio();
        sceKernelExitGame();
        return 1;
    }

    pspDebugScreenPrintf("Mounting ISO9660...\n");
    auto iso = spe::cd::Iso9660::mount(*disc, error);
    if (!iso) {
        fatal_screen(error.c_str());
        hornet::psp::shutdown_audio();
        sceKernelExitGame();
        return 1;
    }

    start_cd_stream(disc_path.c_str());
    load_records(game_dir);
    load_choice(game_dir);
    pedals_held();
    if (g_pad.pedals) pspDebugScreenPrintf("L = brake, R = accelerator, Square / Circle = gears\n");
    trace("disc+iso ok");
    pspDebugScreenPrintf("Starting game...\n");
    spe::gfx::psp_init();
    trace("psp_init ok");

    spe::sat::Machine& m = spe::sat::machine();
    spe::sat::g_psp_vdp1_gpu = spe::gfx::psp_vdp1_gpu();
    m.rate.tick = HORNET_PSP_TICK;
    numbers(g_prof);
    sceKernelRegisterSubIntrHandler(PSP_VBLANK_INT, 0, reinterpret_cast<void*>(vblank_handler), nullptr);
    sceKernelEnableSubIntr(PSP_VBLANK_INT, 0);
    spe::game::rate::g_want_draw = psp_want_draw;
    spe::game::rate::g_draw_done = psp_draw_done;
    spe::game::smooth::g_time = psp_smooth_time;
    spe::game::g_view_round = true;
    spe::game::smooth::g_begin = psp_picture_begin;
    m.vdp1_rasterize = [](spe::sat::Vdp1Frame& f) {
        g_skipped_now = false;
        {   // Sprites hidden (all four sprite priority registers 0): the list would be drawn for nothing.
            const auto& rv = spe::sat::machine().display.regs;
            const std::uint8_t* q = rv.size() > 0xf7 ? rv.data() : nullptr;
            if (q && !(q[0xf0] | q[0xf1] | q[0xf2] | q[0xf3] | q[0xf4] | q[0xf5] | q[0xf6] | q[0xf7])) {
                ++g_skipped_total;
                return;  // (the picture is still composed: g_skipped_now stays false)
            }
        }
        const std::uint64_t t0 = sceKernelGetSystemTimeWide();
        // Behind the clock: drop the picture, not the game's speed. (In the race the drawing pass has decided already.)
        const bool decided = g_pass_decided;
        g_pass_decided = false;
        if (spe::game::rate::g_picture_out ||
            (!decided && g_deadline_us && t0 > g_deadline_us + kLateUs && g_skips < kMaxSkips)) {
            ++g_skips, ++g_skipped_total, g_skipped_now = true;
            g_skip_start = f.start, g_skip_erase = f.erase_word, g_skip_age = 0;
            return;
        }
        g_skips = 0;
        spe::prof::Mark mark(spe::prof::kVdp1);
        const std::uint8_t* vr = spe::sat::g_psp_vdp1_gpu ? spe::sat::machine().mem.vdp1_vram.data() : f.vram.data();
        spe::gfx::psp_rasterize_vdp1(vr, f.erase_word, f.start, f.pixels);
        g_picture_us += sceKernelGetSystemTimeWide() - t0;
        g_rast_us += sceKernelGetSystemTimeWide() - t0;
        ++g_rast_calls;
    };
    m.on_field = [&](spe::sat::Machine& mm) {
        mm.sound.set_effects(kSndEffects);
        mm.display_lazy = true;  // latch VDP2 VRAM/CRAM only for the fields that are drawn (Machine::vblank_out)
        static int frame = 0;
        if (frame == 0 || frame == 60 || frame % 600 == 0) {
            char b[48];
            std::snprintf(b, sizeof b, "on_field frame %d", frame);
            trace(b);
        }
        ++frame;
        g_beat_frame.store(unsigned(frame)), g_beat_us.store(unsigned(sceKernelGetSystemTimeWide()) | 1u);
        if (!g_running.load(std::memory_order_relaxed)) {
            trace("on_field: g_running false -> exit");
            if (g_save_wait) save_records();
            hornet::psp::shutdown_audio();
            spe::gfx::psp_shutdown();
            sceKernelExitGame();
        }

        if (g_save_wait && --g_save_wait == 0) save_records();
        const std::uint64_t t_start = sceKernelGetSystemTimeWide();
        spe::prof::Mark host_mark(spe::prof::kHost);
        {   // Pace to 60 fields/s: without it the machine runs as fast as the CPU allows (game and CD music too fast).
            // A deadline accumulator, so the cheap fields pay back the heavy ones. Here, before the frame is shown: a
            // machine on time shows every frame at the same moment, just after the display's vertical blank begins.
            constexpr std::uint64_t kFieldUs = 16683;
            if (!g_deadline_us || t_start > g_deadline_us + 12 * kFieldUs)
                g_deadline_us = t_start;  // first field / far behind: resync
            g_deadline_us += kFieldUs;
            g_last_sleep_us = 0;
            if (t_start + 300 < g_deadline_us) {
                spe::prof::Mark sleep(spe::prof::kSleep);
                g_last_sleep_us = g_deadline_us - t_start - 100, g_sleep_us += g_last_sleep_us;
                sceKernelDelayThread(unsigned(g_last_sleep_us));
                if (const unsigned blank = g_vblank_us) {  // drift the deadline to 250 us after the blank's start
                    int phase = int((unsigned(sceKernelGetSystemTimeWide()) - blank) % 16683u) - 250;
                    if (phase > 8341) phase -= 16683;
                    g_deadline_us -= std::int64_t(std::clamp(phase / 8, -60, 60));
                }
            }
        }
        spe::gfx::psp_present();  // show the last frame (the GE drew it while the machine ran this field)
        if (g_prev_us) {
            g_total_us += t_start - g_prev_us,
                g_last_field_us = t_start - g_prev_us,
                g_avg_field_us =
                    (g_avg_field_us * 15 + g_last_field_us) / 16;  // game + rasterizer time since the last field ended
            // CPU time of the last whole field: the emulation, plus on_field without its pacing sleep.
            const std::uint64_t busy = g_last_field_us + (g_prev_us - g_prev_start_us) - g_last_sleep_us;
            g_busy_avg_us = (g_busy_avg_us * 63 + busy) / 64;
        }
        g_prev_start_us = t_start;
        {
            // Effects at half rate (22 kHz) while the race needs the time, at full rate where there is plenty; no
            // flapping.
            static int div = 2, held = 0;
            const int want = g_spare_us > (div == 1 ? 5000.0f : 8000.0f) ? 1 : 2;
            if (want == div) held = 0;
            else if (++held > 60) div = want, held = 0;
            spe::snd::g_psp_rate_div = div;
            spe::snd::g_psp_skip_render = kSndMusicOnly;
        }
        const auto pad = hornet::psp::poll_input();
        g_pad.assign(mm.mem.r16(0x06081888), mm.mem.r16(0x0608188a), mm.mem.r16(0x0608188c), mm.mem.r16(0x0608188e));
        const std::uint16_t sat_pad = g_pad.field(pad.buttons, pad.analog_x, mm.mem.r32(0x0605ad10));
        if (g_pad.switch_rate) {
            g_pad.switch_rate = false;
            int& fps = spe::game::smooth::g_fps;
            fps = fps == 60 ? 20 : fps == 20 ? 30 : 60;
            g_pace.reset(fps == 60);
            save_choice();
        }
        if (g_pad.switch_pedals) g_pad.switch_pedals = false, save_choice();
        if (g_pad.switch_numbers) g_pad.switch_numbers = false, numbers(!g_numbers);
        if (spe::game::g_pick_pedals >= 0) {  // the options' key assign page
            const bool pick = spe::game::g_pick_pedals == 1;
            spe::game::g_pick_pedals = -1;
            if (pick != g_pad.pedals) g_pad.pedals = pick, save_choice();
        }
        spe::game::g_shoulder_pedals = g_pad.pedals;
        if (g_pad.leave_race) g_pad.leave_race = false, spe::game::g_leave_race = true;
        mm.analog[0].on = false;
        mm.pad[0] = sat_pad;
        {
            spe::prof::Mark mark(spe::prof::kCd);
            const std::uint64_t tc = sceKernelGetSystemTimeWide();
            psp_cd_field(mm, *disc);
            spe::sat::g_psp_cd_us += sceKernelGetSystemTimeWide() - tc;
        }
        hornet::psp::audio_pump(mm);

        auto* vdp1_dev = dynamic_cast<spe::sat::Vdp1Device*>(mm.mem.device_at(0x25D00000));
        spe::gfx::Vdp2View vdp2;
        vdp2.regs = mm.display.regs.data();
        vdp2.vram = mm.display.vram.data();
        vdp2.cram = mm.display.cram.data();
        vdp2.sprite = vdp1_dev ? vdp1_dev->shown().pixels.data() : nullptr;

        spe::gfx::Vdp1View vdp1;
        vdp1.vram = mm.mem.vdp1_vram.data();

        // The VDP1 picture changes about once a game frame: draw only when it has.
        static std::uint64_t last_rev = ~std::uint64_t(0);
        const std::uint64_t rev = vdp1_dev ? vdp1_dev->shown().revision : 0;
        g_render_us = 0;
        if (g_skipped_now && ++g_skip_age > 4) {  // nothing came after the list left out: draw it now
            static std::vector<std::uint16_t> px;
            spe::gfx::psp_rasterize_vdp1(mm.mem.vdp1_vram.data(), g_skip_erase, g_skip_start, px);
            g_skipped_now = false, last_rev = ~std::uint64_t(0);
        }
        if (rev != last_rev && !g_skipped_now) {
            last_rev = rev;
            const std::uint64_t t0 = sceKernelGetSystemTimeWide();
            {
                spe::prof::Mark mark(spe::prof::kVdp2);
                const std::uint32_t scene =
                    mm.mem.r32(0x0605ad10);  // (the race over the whole screen: renderer_psp.cpp)
                spe::gfx::g_psp_fill = scene == 3 || (scene >= 0x0f && scene <= 0x1d && scene != 0x1a && scene != 0x1b);
                spe::gfx::psp_render_frame(vdp2, vdp1);
            }
            ++g_pr.pictures, ++g_shown;
            g_render_us = sceKernelGetSystemTimeWide() - t0;
            if (g_picture_us)
                g_pace.picture(float(g_picture_us + g_render_us) + 800.0f),
                    g_picture_us = 0;    // (+ its list's sorting)
            mm.display_pending = false;  // the next VRAM/CRAM latch waits for the next VDP1 frame change
            g_rend_us += sceKernelGetSystemTimeWide() - t0;
        }
        if (g_skipped_now)
            mm.display_pending = false;  // skipped picture: do not re-copy VDP2 VRAM every field until the next render
        // (g_skipped_now stays until the next list, or the still-screen case above)
        {
            static unsigned out_seen = 0, out_window = 0, window = 0;
            const unsigned out = g_left_out - out_seen;
            out_seen = g_left_out, out_window += out;
            g_spare_us += (float(g_last_sleep_us) - g_spare_us) * (1.0f / 16.0f);
            if (g_pass_us) {  // the field had a drawing pass: what it cost, drawn or left out
                float& c = g_pass_drew ? g_cost_drawn : g_cost_out;
                const float v = float(t_start - g_pass_us) + float(g_render_us);
                c = c == 0.0f ? v : c + (v - c) * (1.0f / 16.0f);
                g_pass_us = 0;
            }
            if (++window >= 60) {
                if (!g_half && out_window >= 6) g_half = true, g_half_fields = 0;
                window = out_window = 0;
            }
            if (g_half && ++g_half_fields > 180 &&
                g_spare_us > std::max(0.0f, g_cost_drawn - g_cost_out) * 0.5f + 2000.0f)
                g_half = false;
            // The far course's limit follows the time to spare (far_control.h).
            {
                static hornet::FarControl control;
                bool spin = false;
                const std::uint32_t car = mm.mem.r32(0x0607e944);
                if (mm.mem.r32(0x0605ad10) == 0x11 && car >= 0x06078000 && car < 0x060a0000)
                    spin = mm.mem.r32(car + 0x1bc) != 0 || mm.mem.r16(car + 0x250) != 0 ||
                           mm.mem.r16(car + 0x150) != 0 || mm.mem.r32(car + 0xb8) != 0;
                static std::uint64_t snd_was = 0;
                const float snd_us = spe::sat::g_psp_snd_us >= snd_was ? float(spe::sat::g_psp_snd_us - snd_was) : 0.0f;
                snd_was = spe::sat::g_psp_snd_us;
                g_far = control.field(
                    float(g_last_sleep_us), g_spare_us, g_half || out != 0, std::int32_t(mm.mem.r32(0x06063ef0)), spin,
                    kFarMin, mm.rate.tick == 60 ? kFarMax : spe::game::smooth::g_fps == 60 ? kFarMax60 : kFarMax20,
                    spe::game::smooth::behind());
                g_pace.field(float(g_last_sleep_us),
                             float(sceKernelGetSystemTimeWide() - t_start - g_last_sleep_us - g_render_us) + snd_us);
            }
            spe::game::poly::g_far_limit = std::int32_t(g_far * 65536.0f);
        }
        g_inside_us += sceKernelGetSystemTimeWide() - t_start - 0;
        if (g_numbers) prof_text(int(mm.mem.r32(0x0605ad10)));
        if (g_prof) {
            if (g_pr.t_pass_end) g_pr.tail += t_start - g_pr.t_pass_end, g_pr.t_pass_end = 0;
            g_pr.host += sceKernelGetSystemTimeWide() - t_start - g_last_sleep_us;
            if (!g_pr.wall0) g_pr.wall0 = t_start;
            if (++g_pr.fields == 1800) {
                const std::uint64_t now = sceKernelGetSystemTimeWide();
                static std::uint64_t snd0, cd0, v10, copy0, ge0;
                const unsigned n = 1800, np = g_pr.passes ? g_pr.passes : 1;
                char b[560];
                std::snprintf(
                    b, sizeof b,
                    "scene=%02x tick=%d speed=%u%% pictures/s=%u | us/field: wall=%u logic=%u draw_pass=%u "
                    "frame_end=%u host=%u | in them: sound=%u cd=%u vdp1_build=%u vdp2_copy=%u ge_wait=%u | passes=%u "
                    "out=%u sfx_div=%d sfx_off=%d far=%d spare=%d\n",
                    unsigned(mm.mem.r32(0x0605ad10)), int(mm.rate.tick),
                    unsigned(16683ull * n * 100 / (now - g_pr.wall0)),
                    unsigned(g_pr.pictures * 1000000ull / (now - g_pr.wall0)), unsigned((now - g_pr.wall0) / n),
                    unsigned(g_pr.logic / np), unsigned(g_pr.pass / np), unsigned(g_pr.tail / np),
                    unsigned(g_pr.host / n), unsigned((spe::sat::g_psp_snd_us - snd0) / n),
                    unsigned((spe::sat::g_psp_cd_us - cd0) / n), unsigned((spe::sat::g_psp_vdp1_us - v10) / n),
                    unsigned((spe::sat::g_psp_copy_us - copy0) / n), unsigned((spe::gfx::g_prof_ge_wait_us - ge0) / n),
                    g_pr.passes, g_pr.out, spe::snd::g_psp_rate_div, int(spe::snd::g_psp_skip_render), int(g_far),
                    int(g_spare_us));
                snd0 = spe::sat::g_psp_snd_us, cd0 = spe::sat::g_psp_cd_us, v10 = spe::sat::g_psp_vdp1_us,
                copy0 = spe::sat::g_psp_copy_us, ge0 = spe::gfx::g_prof_ge_wait_us;
                g_prof_text += b;
                if (FILE* f = std::fopen("ms0:/hornet_prof.txt", "a"))
                    std::fputs(g_prof_text.c_str(), f), std::fclose(f), g_prof_text.clear();
                g_pr = Prof{};  // (the write's own time is in no line)
                g_deadline_us = 0;
            }
            g_pr.t_field_end = sceKernelGetSystemTimeWide(), g_pr.t_pass = 0;
        }
        g_prev_us = sceKernelGetSystemTimeWide();
        if constexpr (kEnableFieldTrace) {   // log the VDP2 display state each time it changes (screen transitions)
            static std::uint32_t last_key = 0;
            static int logged = 0;
            const std::uint8_t* q = mm.display.regs.data();
            std::uint32_t key = 2166136261u;
            auto mix = [&](int off, int n) { for (int k = off; k < off + n; ++k) key = (key ^ q[k]) * 16777619u; };
            mix(0x00, 2), mix(0x20, 2), mix(0xac, 4), mix(0xc0, 0x18), mix(0xf0, 0x10);
            if (key != last_key && logged < 300) {
                last_key = key, ++logged;
                const std::uint32_t ba = ((std::uint32_t(q[0xac] & 7u) << 17) | (std::uint32_t(q[0xae]) << 9) |
                                          (std::uint32_t(q[0xaf]) << 1)) &
                                         0x7FFFEu;
                const std::uint8_t* vr = mm.display.vram.data();
                char b[240];
                std::snprintf(
                    b, sizeof b,
                    "VDP2chg f=%d TVMD=%02x%02x BGON=%02x%02x BK=%02x%02x WCTL=%02x%02x%02x%02x "
                    "W0=%02x%02x,%02x%02x,%02x%02x,%02x%02x PRIS=%02x%02x PRIN=%02x%02x%02x%02x PRIR=%02x%02x",
                    frame, q[0], q[1], q[0x20], q[0x21], vr[ba], vr[ba + 1], q[0xd0], q[0xd1], q[0xd2], q[0xd3],
                    q[0xc0], q[0xc1], q[0xc2], q[0xc3], q[0xc4], q[0xc5], q[0xc6], q[0xc7], q[0xf0], q[0xf1], q[0xf8],
                    q[0xf9], q[0xfa], q[0xfb], q[0xfc], q[0xfd]);
                trace(b);
                std::snprintf(b, sizeof b, "  scene=%08x", unsigned(mm.mem.r32(0x0605ad10)));
                trace(b);
            }
        }
        if (kEnableFieldTrace && ++g_fields == 120) {
            static int win = 0;
            g_quiet = (++win % 5) != 1;  // log 1 window in 5: a 2 s stutter otherwise
            char b[160];
            std::snprintf(b, sizeof b, "per field (us): between=%u rast=%u (%d lists) render=%u",
                          unsigned(g_total_us / 120), unsigned(g_rast_us / 120), g_rast_calls / 120,
                          unsigned(g_rend_us / 120));
            trace(b);
            {   // REAL time per field (wall clock), the sleep the pacer added, and the time spent inside on_field
                const std::uint64_t now = sceKernelGetSystemTimeWide();
                std::snprintf(b, sizeof b, "WALL us/field=%u (60Hz = 16683) sleep=%u inside_on_field=%u speed=%u%%",
                              unsigned(g_wall0 ? (now - g_wall0) / 120 : 0), unsigned(g_sleep_us / 120),
                              unsigned(g_inside_us / 120),
                              g_wall0 ? unsigned(120ull * 16683 * 100 / (now - g_wall0)) : 0u);
                trace(b);
                g_wall0 = now, g_sleep_us = g_inside_us = 0;
            }
            {
                char sb[200];
                std::snprintf(sb, sizeof sb, "scene=%08x disc_err=[%s]", unsigned(mm.mem.r32(0x0605ad10)),
                              disc ? disc->last_error().c_str() : "");
                trace(sb);
            }
            std::snprintf(b, sizeof b, "snd_us/field=%u cd_us/field=%u skipped_lists=%u",
                          unsigned(spe::sat::g_psp_snd_us / 120), unsigned(spe::sat::g_psp_cd_us / 120),
                          g_skipped_total);
            trace(b);
            std::snprintf(b, sizeof b, "render split us/field: nbg=%u comp=%u gu=%u",
                          unsigned(spe::gfx::g_prof_nbg_us / 120), unsigned(spe::gfx::g_prof_comp_us / 120),
                          unsigned(spe::gfx::g_prof_gu_us / 120));
            trace(b);
            spe::gfx::g_prof_nbg_us = spe::gfx::g_prof_comp_us = spe::gfx::g_prof_gu_us = 0;
            {
                using namespace spe::snd;  // sampled 1 render in 16: us/field = sum * 16 / 120 fields
                const unsigned n = g_psp_prof_n ? g_psp_prof_n : 1;
                std::snprintf(
                    b, sizeof b,
                    "snd split us/field: slots=%u dsp=%u titan=%u | avg active slots=%u.%u dsp_runs=%u%% timed=%u",
                    unsigned(g_psp_prof_us[0] * 16 / 120), unsigned(g_psp_prof_us[1] * 16 / 120),
                    unsigned(g_psp_prof_us[2] * 16 / 120), g_psp_prof_act / n, (g_psp_prof_act * 10 / n) % 10,
                    g_psp_prof_dsp * 100 / n, g_psp_prof_n);
                trace(b);
                g_psp_prof_us[0] = g_psp_prof_us[1] = g_psp_prof_us[2] = 0,
                g_psp_prof_n = g_psp_prof_act = g_psp_prof_dsp = 0;
            }
            std::snprintf(b, sizeof b, "vdp1_draw(incl rast) us/field=%u vdp2_copy us/field=%u",
                          unsigned(spe::sat::g_psp_vdp1_us / 120), unsigned(spe::sat::g_psp_copy_us / 120));
            trace(b);
            spe::sat::g_psp_vdp1_us = spe::sat::g_psp_copy_us = 0;
            spe::sat::g_psp_snd_us = spe::sat::g_psp_cd_us = 0, g_skipped_total = 0;
            unsigned pumped, blocks, under;
            hornet::psp::audio_stats(pumped, blocks, under);
            int empty, rbg;
            bool on;
            spe::gfx::psp_debug_counts(empty, rbg, on);
            const std::uint8_t* r = mm.display.regs.data();
            std::snprintf(b, sizeof b, "audio pumped=%u blocks=%u underruns=%u | rbg0 on=%d empty=%d drawn=%d",
                          pumped, blocks, under, int(on), empty, rbg);
            trace(b);
            std::snprintf(b, sizeof b, "regs BGON=%02x%02x PRIR=%02x%02x CHCTLB=%02x%02x RPMD=%02x%02x", r[0x20],
                          r[0x21], r[0xfc], r[0xfd], r[0x2a], r[0x2b], r[0xb0], r[0xb1]);
            trace(b);
            {
                unsigned walk, dots, lines, rects;
                spe::gfx::psp_raster_stats(walk, dots, lines, rects);
                std::snprintf(b, sizeof b, "raster per 120 fields: walk_us=%u dots=%u lines=%u rects=%u calls=%d", walk,
                              dots, lines, rects, g_rast_calls);
                trace(b);
                char pb[640];
                spe::gfx::psp_raster_profile(pb, sizeof pb);
                trace(pb);
                char nb[1024];
                spe::gfx::psp_nbg_report(nb, sizeof nb);
                trace(nb);
            }
            static int report = 0;
            if (++report == 1 || report == 8) {
                for (int off = 0; off < 0x120; off += 64) {
                    char line[160];
                    int len = std::snprintf(line, sizeof line, "VDP2 %03x:", off);
                    for (int k = off; k < off + 64 && k < 0x120; ++k)
                        len += std::snprintf(line + len, sizeof line - len, "%02x", r[k]);
                    trace(line);
                }
            }
            g_rast_us = g_rend_us = g_total_us = 0;
            g_rast_calls = g_fields = 0;
            g_quiet = false;
        }
    };

    // On PSP core::crash() ends in abort() -> sceKernelExitGame(), which hides the real error: throw instead.
    spe::sat::fatal_throws = true;
    trace("run_game start");
    try {
        if (!spe::game::run_game(m, *disc, *iso, error)) {
            fatal_screen(error.c_str());
        } else {
            trace("run_game returned true");
            fatal_screen("run_game returned normally");
        }
    } catch (const spe::sat::FatalError& e) {
        fatal_screen(e.message.c_str());
    } catch (const std::exception& e) {
        fatal_screen(e.what());
    } catch (...) {
        fatal_screen("unknown C++ exception");
    }
    trace("end of main");

    hornet::psp::shutdown_audio();
    spe::gfx::psp_shutdown();
    sceKernelExitGame();
    return 0;
}
#endif
