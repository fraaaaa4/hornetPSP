// The parts of the PSP's graphics library that src/gfx/renderer_psp.cpp uses, for the test programs. What matters to a
// picture is in soft_gu.h; the rest does nothing.
#pragma once
#include <cstdint>

enum { GU_DIRECT };
enum { GU_PSM_5650, GU_PSM_5551, GU_PSM_4444, GU_PSM_8888, GU_PSM_T4, GU_PSM_T8 };
enum {
    GU_SCISSOR_TEST = 100, GU_GEQUAL, GU_DEPTH_TEST, GU_CW, GU_FLAT, GU_CULL_FACE, GU_TEXTURE_2D,
    GU_TFX_REPLACE = 200, GU_TCC_RGBA, GU_ALPHA_TEST, GU_GREATER, GU_LINEAR, GU_NEAREST, GU_CLAMP, GU_BLEND, GU_ADD,
    GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, GU_SMOOTH, GU_TFX_MODULATE
};
enum { GU_FALSE, GU_TRUE };
enum { GU_COLOR_BUFFER_BIT = 1, GU_DEPTH_BUFFER_BIT = 2 };
enum { GU_LINES = 1, GU_TRIANGLE_STRIP = 4, GU_SPRITES = 6 };
enum {
    GU_TEXTURE_16BIT = 2, GU_TEXTURE_32BITF = 3, GU_COLOR_8888 = 7 << 2, GU_VERTEX_16BIT = 2 << 7,
    GU_VERTEX_32BITF = 3 << 7, GU_TRANSFORM_2D = 1 << 23
};

// in soft_gu.h
std::uint64_t sceKernelGetSystemTimeWide();
void sceKernelDcacheWritebackRange(const void*, unsigned);
void sceKernelDcacheWritebackInvalidateRange(const void*, unsigned);
void sceGuScissor(int, int, int, int);
void sceGuEnable(int);
void sceGuDisable(int);
void sceGuShadeModel(int);
void sceGuTexMode(int, int, int, int);
void sceGuTexImage(int, int, int, int, const void*);
void sceGuTexFunc(int, int);
void sceGuClutMode(unsigned, unsigned, unsigned, unsigned);
void sceGuClutLoad(int, const void*);
void sceGuBlendFunc(int, int, int, unsigned, unsigned);
void sceGuClearColor(unsigned);
void* sceGuGetMemory(int);
void sceGuDrawArray(int, int, int, const void*, const void*);
void sceGuSendCommandi(int, int);

inline void sceGuInit() {}
inline void sceGuTerm() {}
inline void sceGuStart(int, void*) {}
inline int sceGuFinish() { return 0; }
inline int sceGuSync(int, int) { return 0; }
inline void sceGuDrawBuffer(int, void*, int) {}
inline void sceGuDispBuffer(int, int, void*, int) {}
inline void sceGuDepthBuffer(void*, int) {}
inline void sceGuSwapBuffers() {}
inline void sceGuDisplay(int) {}
inline void sceDisplayWaitVblankStart() {}
inline void sceGuOffset(int, int) {}
inline void sceGuViewport(int, int, int, int) {}
inline void sceGuDepthRange(int, int) {}
inline void sceGuDepthFunc(int) {}
inline void sceGuFrontFace(int) {}
inline void sceGuTexFlush() {}
inline void sceGuAlphaFunc(int, int, int) {}
inline void sceGuTexFilter(int, int) {}
inline void sceGuTexWrap(int, int) {}
inline void sceGuClearDepth(int) {}
inline void sceGuClear(int) {}
