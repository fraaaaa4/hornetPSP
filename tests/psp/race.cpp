// A race's picture from start to end, without the game's data: a made-up course and cars go through the polygon
// writers, the sort, the drawing commands and the renderer, and come out as a picture.
//
//   race far z cars turn out.ppm
//     far   how far the course is seen, in world units; 0: the original's 192
//     z     where the camera stands on the course
//     cars  how many cars are ahead
//     turn  where it looks, in degrees from straight ahead
#include <random>

#include "soft_gu.h"

#include "game/functions.h"
#include "game/poly_writers.h"
#include "game/wide.h"

using namespace spe;
using namespace spe::game;

namespace {

// Where the made-up data goes, in the Saturn's memory
constexpr u32 kCarCorners = 0x00200000, kCarFaces = 0x00202000;  // the car's model
constexpr u32 kCellCount = 0x00204000, kCellFaces = 0x00208000;  // per cell of the course: how many faces, which
constexpr u32 kCorners = 0x00210000, kFaces = 0x00260000;        // the course's model
constexpr u32 kMatrix = 0x06089000, kCourseMatrix = 0x06089100;
constexpr u32 kVram = 0x25c00000;  // the first graphics chip's memory

// The game's own places
constexpr u32 kDepths = 0x0606a4f8, kRecords = 0x0608ac20;  // what the writers fill: a depth and 24 bytes a polygon
constexpr u32 kCommands = 0x0606bdfc;                       // what f_06007bcc makes of them, 32 bytes each
constexpr u32 kFrontCount = 0x060620d0, kBackCount = 0x060620d4;  // cars and such; the course (from 600)
constexpr u32 kTextures = 0x06063f5c, kTextureOf = 0x060684ec;

int fixed(float f) { return int(f * 65536); }

// Adds faces and their corners to a model.
struct Model {
    u32 corners_at, faces_at;
    int corners = 0, faces = 0;
    void corner(float x, float y, float z) {
        const float p[3] = {x, y, z};
        for (int k = 0; k < 3; k++) mem().w32(corners_at + 12 * corners + 4 * k, fixed(p[k]));
        corners++;
    }
    // bits: 2 seen from both sides, 8 (always) textured
    void face(float nx, float ny, float nz, int bits, int texture, int a, int b, int c, int d) {
        const u32 at = faces_at + 24 * faces++;
        mem().w32(at, fixed(nx)), mem().w32(at + 4, fixed(ny)), mem().w32(at + 8, fixed(nz));
        mem().w16(at + 12, bits), mem().w16(at + 14, texture);
        mem().w16(at + 16, a), mem().w16(at + 18, b), mem().w16(at + 20, c), mem().w16(at + 22, d);
    }
    void quad(const float p[4][3], int texture, int bits) {
        for (int k = 0; k < 4; k++) corner(p[k][0], p[k][1], p[k][2]);
        face(0, 1, 0, bits | 8, texture, corners - 4, corners - 3, corners - 2, corners - 1);
    }
};

// 64 x 64 cells of 32 units: a straight road with grass that rises on both sides, kerbs' boards and signs.
void make_course() {
    mem().w32(0x0607ead8, 0);  // which course
    for (u32 at : {0x06062248u, 0x0606224cu}) mem().w32(at, kCorners);
    for (u32 at : {0x06062230u, 0x06062234u}) mem().w32(at, kFaces);
    mem().w32(0x06062260, kCellCount);
    for (u32 at : {0x06062264u, 0x0606226cu}) mem().w32(at, kCellFaces);
    mem().w32(0x06062268, 0x0020c000);  // (a second set of cells: empty)
    for (int i = 0; i < 4096; i++) mem().w16(0x0020c000 + 2 * i, 0);

    Model m{kCorners, kFaces};
    for (int row = 0; row < 64; row++)
        for (int col = 0; col < 64; col++) {
            const int first = m.faces, side = col - 32;
            const float x0 = col * 32 - 1024, z0 = 1024 - row * 32 - 32;
            const bool room = kCorners + 12 * (m.corners + 60) < kFaces && kFaces + 24 * (m.faces + 20) < 0x00300000;
            if (col >= 26 && col <= 37 && row >= 2 && row < 44 && room) {
                for (int h = 0; h < 2; h++)
                    for (int g = 0; g < 2; g++) {
                        const float x = x0 + 16 * g, z = z0 + 16 * h;
                        const float y = side < -3 || side > 3 ? (std::abs(side) - 3) * 2.f : 0;
                        const float p[4][3] = {{x, y, z + 16}, {x + 16, y, z + 16}, {x + 16, y, z}, {x, y, z}};
                        const bool road = side == 0 || side == -1;
                        m.quad(p, road ? ((row + h) & 1 ? 1 : 2) : ((row + col + h) & 1 ? 3 : 4), 2);
                    }
                const bool sign = col == 28 || col == 35;
                if (((col == 30 || col == 33) && row % 2 == 0) || sign) {
                    const float x = x0 + (col == 30 ? 30 : 2), z = z0 + 16, top = sign ? 22 : 14;
                    const float p[4][3] = {{x - 4, top, z}, {x + 4, top, z}, {x + 4, 0, z}, {x - 4, 0, z}};
                    m.quad(p, sign ? 6 : 5, 0);
                }
            }
            mem().w16(kCellCount + 2 * (row * 64 + col), m.faces - first);
            mem().w32(kCellFaces + 4 * (row * 64 + col), 24 * first);
        }
}

// A rounded box of 10 x 16 faces.
Model make_car() {
    Model m{kCarCorners, kCarFaces};
    for (int i = 0; i <= 10; i++)
        for (int j = 0; j < 16; j++) {
            const float t = j * 6.2831853f / 16, from_middle = std::fabs(i / 5.f - 1);
            const float w = 1.6f - .8f * from_middle * from_middle;
            m.corner(std::cos(t) * w * 1.3f, std::sin(t) * w * .7f + 1.f, (i - 5) * .9f);
        }
    for (int i = 0; i < 10; i++)
        for (int j = 0; j < 16; j++) {
            const int a = i * 16 + j, b = i * 16 + (j + 1) % 16;
            const float t = (j + .5f) * 6.2831853f / 16;
            m.face(-std::cos(t), -std::sin(t), 0, 0, (i + j) & 1 ? 7 : 8, a, b, b + 16, a + 16);
        }
    return m;
}

// Eight textures of 64 x 32 dots, 16 colours each: a grid in a frame.
void make_textures() {
    mem().w32(kTextures, kVram);
    for (int t = 1; t < 9; t++) {
        mem().w16(kTextureOf + 2 * t, t);
        const u32 entry = kTextures + 8 + 8 * t, dots = 0x3000 + 0x100 * t;  // in eights of bytes
        mem().w32(entry, dots), mem().w16(entry + 4, 8 << 8 | 32), mem().w16(entry + 6, 0);
        const auto dot = [](int x, int y) {
            if (x % 16 == 0 || y % 8 == 0) return 2;
            if (x < 3 || y < 3 || x > 60 || y > 28) return 3;
            return (x / 16 + y / 8) & 1 ? 4 : 5;
        };
        for (int y = 0; y < 32; y++)
            for (int x = 0; x < 64; x += 2) mem().w8(kVram + dots * 8 + y * 32 + x / 2, dot(x, y) << 4 | dot(x + 1, y));
    }
    for (int i = 0; i < 16; i += 4) mem().w32(0x06028178 + i, 2);  // the commands' drawing modes and colours
    mem().w16(0x06028174, 0x0080), mem().w16(0x06028176, 0x0080);
}

void make_colours(Screen& s) {
    static const int fixed_ones[16] = {0,      0,      0x7fff, 0x4210, 0x294a, 0x35ad, 0x001f, 0x03e0,
                                       0x7c00, 0x03ff, 0x7fe0, 0x7c1f, 0x56b5, 0x6318, 0x2108, 0x1ce7};
    for (int i = 0; i < 2048; i++)
        s.colours[2 * i] = fixed_ones[i & 15] >> 8, s.colours[2 * i + 1] = fixed_ones[i & 15];
}

struct Camera {
    float z, cosine, sine;
    static constexpr float kHeight = 9;
    // The matrix of a thing that stands at x y z.
    void place(u32 at, float x, float y, float zz) const {
        const float rows[3][3] = {{cosine, 0, -sine}, {0, 1, 0}, {sine, 0, cosine}};
        const float d[3] = {x, y - kHeight, zz - z};
        for (int i = 0; i < 3; i++) {
            float t = 0;
            for (int j = 0; j < 3; j++) mem().w32(at + 4 * (3 * i + j), fixed(rows[i][j])), t += rows[i][j] * d[j];
            mem().w32(at + 36 + 4 * i, fixed(t));
        }
    }
};

}  // namespace

int main(int argc, char** argv) {
    if (argc < 6) return std::fprintf(stderr, "race far z cars turn out.ppm\n"), 2;
    new_machine();
    const float far = std::atof(argv[1]), turn = std::atof(argv[4]) * 3.14159265f / 180;
    const int cars = std::atoi(argv[3]);
    const Camera camera{float(std::atof(argv[2])), std::cos(turn), std::sin(turn)};
    static Screen screen;
    make_course(), make_textures(), make_colours(screen);
    const Model car = make_car();

    // the camera
    mem().w32(0x0608a52c, kMatrix), mem().w32(0x06089edc, kCourseMatrix);  // the game's pointers to its matrices
    camera.place(kMatrix, 0, 0, 0), camera.place(kCourseMatrix, 0, 0, 0);
    mem().w32(0x06063df8, 0), mem().w32(0x06063e00, fixed(camera.z));  // its place on the course
    mem().w32(0x06063f08, 0x20000);                                    // the nearest depth
    mem().w32(kFrontCount, 0), mem().w32(kBackCount, 600);

    // the writers: the course, then each car
    poly::g_far_limit = int((far > 0 ? far : 192) * 65536);
    wide::horizon();
    for (int c = 0; c < cars; c++) {
        const float ahead = 14 + c * 7, side = ((c * 37) % 5 - 2) * 4.f;
        camera.place(kMatrix, side * camera.cosine + ahead * camera.sine, 0,
                     camera.z + ahead * camera.cosine - side * camera.sine);
        f_06032158(Ptr<uint>(kCarCorners), car.corners);
        f_06031df4(kCarFaces, 0, car.faces);
    }

    // the course's polygons behind the cars', as the game does it; sorted; made into commands
    u32 front = mem().r32(kFrontCount), back = mem().r32(kBackCount) - 600, all = front + back;
    for (u32 i = 0; i < back; i++) {
        mem().w16(kDepths + 2 * (front + i), mem().r16(kDepths + 2 * (600 + i)));
        for (int j = 0; j < 24; j += 4)
            mem().w32(kRecords + 24 * (front + i) + j, mem().r32(kRecords + 24 * (600 + i) + j));
    }
    f_0602c494(all, Ptr<u16>(kDepths));
    mem().w32(kFrontCount, all), mem().w32(0x060785fc, kCommands), mem().w32(0x0605a008, 1), mem().w32(0x0607ebc4, 0);
    poly::g_fade_master = 0;
    f_06007bcc();

    // the list: the screen's size, its middle, the commands, the end
    const auto w = [](int at, int v) { mem().w16(kVram + at, v); };
    w(0x00, 9), w(0x14, 351), w(0x16, 223);
    w(0x20, 10), w(0x2c, 176), w(0x2e, 127);
    std::memcpy(mem().vdp1_vram.data() + 0x40, sat::g_wh_base + (kCommands & 0xfffff), all * 32);
    w(0x40 + all * 32, 0x8000);
    screen.show(mem());
    std::printf("far %.0f: %u polygons, %d drawn, %d of them fading\n", far, all, soft::strips, soft::faded);
    return soft::save_ppm(argv[5]) ? 0 : 1;
}
