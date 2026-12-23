cmake_minimum_required(VERSION 3.25)
# Hornet: the native PC port of Daytona USA (Saturn), started from the Saturn Port Engine kit.
project(Hornet LANGUAGES C CXX)

# psp-cmake without -DCMAKE_BUILD_TYPE compiles with no optimization at all: the emulator is then several times slower.
if(PSP)
  add_compile_options($<$<NOT:$<CONFIG:Release>>:-O2>)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32 AND NOT PSP)
  message(FATAL_ERROR "The kit targets Windows PC or PSP (pass -DPSP=ON or use psp-cmake).")
endif()

# Static C/C++ runtime (/MT), set before any target so fetched dependencies build with it too: the exe runs without
# the Visual C++ redistributable (the owner's one-click portable build).
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Debug information in every build, so crash reports (src/core/crash.cpp) name functions and lines.
if(MSVC)
  add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:/Zi>)
  add_link_options(/DEBUG /OPT:REF /OPT:ICF)
endif()

list(APPEND CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/cmake")
if(PSP)
  add_compile_options(-fno-pic -fno-PIC -ffunction-sections -fomit-frame-pointer)
  # The functions a race runs lie side by side in the order they need each other (tools/psp/code_order.ld: found by trying
  # placements on a trace of a race): the PSP's instruction cache is 16 KB, and by chance they threw each other out of it.
  add_link_options(-ffunction-sections -Wl,--section-ordering-file=${CMAKE_SOURCE_DIR}/tools/psp/code_order.ld -Wl,-Map=${CMAKE_BINARY_DIR}/hornet.map)
  enable_language(ASM)  # src/game/vfpu.S
endif()

include(SpeCompilerRules)
include(Libchdr)
if(NOT PSP)
  include(Sdl3)
endif()

enable_testing()

add_subdirectory(src/core)
add_subdirectory(src/cd)
add_subdirectory(src/snd)
add_subdirectory(src/sat)
add_subdirectory(src/game)
if(NOT PSP)
  add_subdirectory(src/rhi)
endif()
add_subdirectory(src/gfx)
add_subdirectory(src/host)
add_subdirectory(src/app)
if(NOT PSP)
  add_subdirectory(tests)
endif()
