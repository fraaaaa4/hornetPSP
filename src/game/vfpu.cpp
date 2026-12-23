#include "game/vfpu.h"

#include <cmath>
#include <cstring>

#if defined(__PSP__) || defined(HORNET_VEC_C)
#define HORNET_VEC 1
extern "C" void dv_points(const std::int32_t* in, std::int32_t* out, int fours, const float* k);
extern "C" void dv_face(const void* const* list, float* out, int fours, const float* k);
extern "C" void dv_mesh(const float (*in)[4], void* out, int fours, const float* k);
extern "C" void dv_mesh_face(const void* normals, void* out, int fours, const float* k);
#endif

namespace spe::game::vec {

void Points::set(std::int32_t near_depth, std::int32_t max_y) {
    if (near == near_depth && y_max == max_y) return;
    near = near_depth, y_max = max_y;
    const float head[8] = {160, -160, 16, 32, 1, 2, 4, 8};
    std::memcpy(k, head, sizeof head);
    const float four[8] = {-176, 176, -127, 81, -400, 401, float(max_y + 1), float(near_depth) / 65536.0f};
    for (int i = 0; i < 32; ++i) k[8 + i] = four[i / 4];
}

void Points::set_rows(const std::int32_t* m) {
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) k[40 + 4 * i + j] = float(m[3 * i + j]) * (1.0f / 65536.0f);
        k[43 + 4 * i] = float(m[9 + i]) * (1.0f / 65536.0f);
    }
}

#if HORNET_VEC
void mesh(const float (*in)[4], int corners, const Normal* normals, int polygons, Work& out, const Points& p) {
    dv_mesh(in, out.corner, (corners + 3) >> 2, p.k);
    dv_mesh_face(normals, out.corner, (polygons + 3) >> 2, p.k + 40);
}
void points(const std::int32_t* in, std::int32_t* out, int n, const Points& p) {
    dv_points(in, out, (n + 3) >> 2, p.k);
}
void face(const void** list, float* out, int n, const std::int32_t* rows) {
    alignas(16) static float k[12];
    for (int i = 0; i < 9; ++i) k[i / 3 * 4 + i % 3] = float(rows[i]) * (1.0f / 65536.0f);
    for (int i = n; i & 3; ++i) list[2 * i] = list[0], list[2 * i + 1] = list[1];
    dv_face(list, out, (n + 3) >> 2, k);
}

// The same questions to both; nothing in them so near a limit that rounding would decide.
static bool trial() {
    alignas(16) static std::int32_t in[16][4], out[16][4];
    alignas(16) static std::uint32_t rec[16][4];
    alignas(16) static float f[16];
    static const void* list[32];
    static Points p;
    std::uint32_t s = 4711;
    const auto rnd = [&s](int m) { return int((s = s * 1103515245u + 12345u) >> 8 & 0x3fffffu) % (2 * m + 1) - m; };
    const std::int32_t rows[9] = {60000, -12000, 9000, 15000, 58000, -21000, -7000, 23000, 61000};
    p.set(0x20000, 200);
    for (int i = 0; i < 16; ++i) {
        in[i][2] = i == 3 ? 0x10000 : i == 7 ? -0x50000 : 0x60000 + (rnd(0x40000) & ~0xff), in[i][3] = 0x10000;
        in[i][0] = i == 5 ? 0x300000 : rnd(0x80000) | 0x55, in[i][1] = i == 9 ? 0x300000 : rnd(0x60000) | 0x55;
        for (int j = 0; j < 3; ++j) rec[i][j] = __builtin_bswap32(std::uint32_t(rnd(65536)));
        list[2 * i] = in[i], list[2 * i + 1] = rec[i];
    }
    points(in[0], out[0], 16, p), face(list, f, 16, rows);
    bool ok = true;
    for (int i = 0; i < 16; ++i) {
        const float x = float(in[i][0]) / 65536.0f, y = float(in[i][1]) / 65536.0f, z = float(in[i][2]) / 65536.0f,
                    sx = 160 * x / z, sy = -160 * y / z;
        if (z > 2) {
            const int code = (sx < -176) | (sx >= 176) << 1 | (sy < -127) << 2 | (sy >= 81) << 3 |
                             int(sx >= 401 || sx < -400 || sy >= 201 || sy < -400) << 5;
            const auto near_int = [](float v) { return std::fabs(v - std::floor(v + 0.5f)) < 0.002f; };
            if (!near_int(sx) && out[i][0] != int(std::floor(sx))) ok = false;
            if (!near_int(sy) && out[i][1] != int(std::floor(sy))) ok = false;
            if (!near_int(sx) && !near_int(sy) && out[i][2] != code) ok = false;
        } else if (!(out[i][2] & kNear)) ok = false;
        float n[3], dot = 0;
        for (int r = 0; r < 3; ++r) {
            n[r] = 0;
            for (int j = 0; j < 3; ++j)
                n[r] +=
                    float(rows[3 * r + j]) / 65536.0f * (float(std::int32_t(__builtin_bswap32(rec[i][j]))) / 65536.0f);
            dot += n[r] * float(in[i][r]) / 65536.0f;
        }
        if (std::fabs(dot) > 0.01f && std::fabs(f[i] - dot) > 0.001f * std::fabs(dot) + 0.001f) ok = false;
    }
    // The kept models' way: the same corners and normals, brought there by a matrix.
    const std::int32_t m[12] = {60000, -12000, 9000, 15000, 58000, -21000, -7000, 23000, 61000, 0x30000, -0x18000, 0x240000};
    alignas(16) static float v[16][4];
    alignas(16) static Normal nm[16];
    static Work w;
    for (int i = 0; i < 16; ++i) {
        for (int j = 0; j < 3; ++j) v[i][j] = float(rnd(0x200000)) / 65536.0f;
        v[i][3] = 1;
        nm[i] = {float(rnd(65536)) / 65536.0f, float(rnd(65536)) / 65536.0f, float(rnd(65536)) / 65536.0f, 32 * ((5 * i) & 15)};
    }
    p.set_rows(m), mesh(v, 16, nm, 16, w, p);
    for (int i = 0; i < 16; ++i) {
        float c[3], q[3], d = 0;
        for (int j = 0; j < 3; ++j) c[j] = p.k[40 + 4 * j] * v[i][0] + p.k[41 + 4 * j] * v[i][1] + p.k[42 + 4 * j] * v[i][2] + p.k[43 + 4 * j];
        const auto close = [](float a, float b) { return std::fabs(a - b) <= 0.0005f * std::fabs(b) + 0.002f; };
        const Corner& o = w.corner[i];
        for (int j = 0; j < 3; ++j) ok = ok && close(o.cam[j], c[j]);
        ok = ok && close(float(o.z) / 65536.0f, c[2]) && !(o.code & kNear) == (c[2] > 2.0f);
        if (c[2] > 2.5f) {
            const float sx = 160 * c[0] / c[2], sy = -160 * c[1] / c[2];
            ok = ok && std::fabs(float(o.x) + 0.5f - sx) < 0.52f && std::fabs(float(o.y) + 0.5f - sy) < 0.52f;
            if (std::fabs(sx + 176) > 0.1f) ok = ok && !(o.code & kLeft) == (sx > -176);
            if (std::fabs(sy - 81) > 0.1f) ok = ok && !(o.code & kBottom) == (sy < 81);
        }
        const float* const f0 = w.corner[nm[i].first / 32].cam;
        for (int j = 0; j < 3; ++j) q[j] = p.k[40 + 4 * j] * nm[i].x + p.k[41 + 4 * j] * nm[i].y + p.k[42 + 4 * j] * nm[i].z, d += q[j] * f0[j];
        if (std::fabs(d) > 0.05f) ok = ok && (w.front[i] > 0) == (d > 0);
    }
    return ok;
}
bool ready() {
    if (g_state == 0) g_state = trial() ? 1 : -1;
    return g_state > 0 && !g_off;
}
#else
void points(const std::int32_t*, std::int32_t*, int, const Points&) {}
void face(const void**, float*, int, const std::int32_t*) {}
void mesh(const float (*)[4], int, const Normal*, int, Work&, const Points&) {}
bool ready() { return false; }
#endif

}  // namespace spe::game::vec
