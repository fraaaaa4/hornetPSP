// The polygon writers with random models and cameras: every way through them, compared as numbers.
//
//   faces          a line for each of 4000 rounds: polygons written, a checksum
//   faces all      every polygon: round, depth, ten numbers. To see how far two versions are apart
#include <chrono>
#include <cmath>
#include <cstdio>
#include <random>

#include "soft_gu.h"

#include "game/functions.h"

using namespace spe::game;

int main(int argc, char**) {
    static spe::sat::Memory m;
    std::mt19937 r(11);
    const auto pick = [&r](int a, int b) { return a + int(r() % unsigned(b - a + 1)); };
    constexpr u32 kMatrix = 0x06089000, kCourseMatrix = 0x06089100, kCorners = 0x00240000, kFaces = 0x00280000;
    constexpr u32 kDepths = 0x0606a4f8, kRecords = 0x0608ac20, kFrontCount = 0x060620d0, kBackCount = 0x060620d4;
    m.w32(0x0608a52c, kMatrix), m.w32(0x06089edc, kCourseMatrix);
    long written = 0;
    double seconds = 0;
    for (int round = 0; round < 4000; round++) {
        for (u32 at : {kMatrix, kCourseMatrix}) {
            const float a = pick(0, 6283) / 1000.f;
            const int c = int(cosf(a) * 65536), s = int(sinf(a) * 65536);
            // (in this order: braces keep it, and with it the random numbers)
            const int v[12] = {c,
                               pick(-3000, 3000),
                               s,
                               pick(-3000, 3000),
                               65536,
                               pick(-3000, 3000),
                               -s,
                               pick(-3000, 3000),
                               c,
                               pick(-300000, 300000),
                               pick(-200000, 200000),
                               pick(-100000, 2000000)};
            for (int i = 0; i < 12; i++) m.w32(at + 4 * i, v[i]);
        }
        m.w32(0x06063f08, pick(0, 3) ? 0x6666 : pick(1, 300000));  // the nearest depth
        m.w32(0x06063f54, pick(-400000, 400000)), m.w16(0x0605be36, pick(0, 1));

        const bool small = round & 1;  // models come with corners of 16 or of 32 bits
        const int corners = pick(8, 120);
        for (int i = 0; i < corners; i++) {
            const int p[3] = {pick(-900000, 900000), pick(-300000, 300000), pick(-900000, 900000)};
            for (int j = 0; j < 3; j++)
                if (small)
                    m.w16(kCorners + 6 * i + 2 * j, p[j] >> 11);
                else
                    m.w32(kCorners + 12 * i + 4 * j, p[j]);
        }
        const int faces = pick(1, 60);
        for (int i = 0; i < faces; i++) {
            const u32 at = kFaces + 24 * i;
            for (int j = 0; j < 3; j++) m.w32(at + 4 * j, pick(-65536, 65536));
            const int kind = pick(0, 4), textured = pick(0, 1) ? 8 : 0;
            m.w16(at + 12, kind | textured | pick(0, 15) << 4);
            m.w16(at + 14, pick(0, 5) ? pick(0, 0xffff) : 0x97);
            const int near_by = pick(0, corners - 1);
            for (int k = 0; k < 4; k++)
                m.w16(at + 16 + 2 * k, pick(0, 2) ? (near_by + k) % corners : pick(0, corners - 1));
        }

        const int front = pick(0, 500), back = 600 + pick(0, 400);
        m.w32(kFrontCount, front), m.w32(kBackCount, back);
        const auto start = std::chrono::steady_clock::now();
        if (small) {
            f_0602af3c(kFaces, kCorners, 7, faces), f_0602b9e0(kFaces, kCorners, 9, faces);
            f_0602b328(kFaces, kCorners, 3, faces), f_0602bdcc(kFaces, kCorners, 5, faces);
        } else {
            f_0602a834(kFaces, kCorners, 7, faces), f_0602abb8(kFaces, kCorners, 9, faces);
            f_06029bf4(kFaces, kCorners, 3, faces), f_0602a214(kFaces, kCorners, 5, faces);
            f_06032158(Ptr<uint>(kCorners), corners), f_06031df4(kFaces, 2, faces);
            f_06031d8c(Ptr<uint>(kCorners), corners), f_06031a28(kFaces, 4, faces);
        }
        seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

        const int front_end = m.r32(kFrontCount), back_end = m.r32(kBackCount);
        written += front_end - front + back_end - back;
        u32 sum = 2166136261u;
        const auto mix = [&sum](u32 v) { sum = (sum ^ v) * 16777619u; };
        mix(front_end), mix(back_end);
        const int parts[2][2] = {{front, front_end}, {back, back_end}};
        for (const auto& part : parts)
            for (int i = part[0]; i < part[1]; i++) {
                if (argc > 1) std::printf("%d %d", round, m.r16(kDepths + 2 * i));
                for (int j = 1; j < 6; j++) {
                    const u32 two = m.r32(kRecords + 24 * i + 4 * j);
                    mix(two);
                    if (argc > 1) std::printf(" %d %d", std::int16_t(two >> 16), std::int16_t(two));
                }
                mix(m.r16(kDepths + 2 * i));
                if (argc > 1) std::puts("");
            }
        if (argc == 1) std::printf("%d %d %08x\n", front_end - front, back_end - back, sum);
    }
    std::fprintf(stderr, "%ld polygons written in %.3f s\n", written, seconds);
}
