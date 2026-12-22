// Runs a function of the game that is not ported from the disc's own program in work RAM (sh2_run.cpp).
#pragma once

#include <cstdint>
#include <type_traits>

#include "game/port.h"

namespace spe::game {

// The function at `address` with its arguments (r4..r7, then the stack); its r0.
std::uint32_t sh2_run(std::uint32_t address, const std::uint32_t* args, int count);
// `address` is always interpreted when interpreted code reaches it (a stub, or a port whose results are not in r0).
void sh2_interpret(std::uint32_t address);
void sh2_interpret_unusual(const sat::Machine& m);
// Arguments past r7 for the next call through a code address (registry.cpp takes them and clears the flag).
inline std::uint32_t g_stack_args[4] = {};
inline bool g_stack_args_set = false;

// A generated stub's body.
template <class R, class... A>
R sh2_stub(std::uint32_t address, A... a) {
    const std::uint32_t r[sizeof...(A) + 1] = {to_u32(a)..., 0};
    const std::uint32_t r0 = sh2_run(address, r, int(sizeof...(A)));
    if constexpr (std::is_void_v<R>) return (void)r0;
    else if constexpr (IsPtr<R>::value) return R(r0);
    else if constexpr (std::is_class_v<R>) unported(address);
    else return static_cast<R>(r0);
}

}  // namespace spe::game
