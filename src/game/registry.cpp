// Registers every function of APROG.BIN with the machine, so a call through a code address reaches its port (or its
// stub), and the two port.h helpers that are not inline (after Stratos's src/game/registry.cpp). Arguments arrive as
// SH-2 registers r4..r7 and are converted to the port's parameter types.
#include <cstdio>
#include <utility>

#include "game/functions.h"
#include "game/sh2_run.h"

namespace spe::game {

namespace {

template <class T>
T from_reg(std::uint32_t v) {
    if constexpr (IsPtr<T>::value) return T(v);
    else return static_cast<T>(v);
}

template <class R>
std::uint32_t to_reg(R v) {
    if constexpr (IsPtr<R>::value) return v.addr;
    // Results the SH-2 code leaves in r1-r3 are not r0: a call through a code address gets 0.
    else if constexpr (std::is_class_v<R>) return 0;
    else return static_cast<std::uint32_t>(v);
}

template <class R, class... A, std::size_t... I>
std::uint32_t invoke(R (*f)(A...), const std::uint32_t* r, std::index_sequence<I...>) {
    // Parameters past r7 come from the SH-2 stack; a call through a code address passes 0 for them.
    if constexpr (std::is_void_v<R>) {
        f(from_reg<A>(r[I])...);
        return 0;
    } else {
        return to_reg(f(from_reg<A>(r[I])...));
    }
}

template <class R, class... A>
constexpr std::size_t arity(R (*)(A...)) { return sizeof...(A); }

template <auto F>
std::uint32_t thunk(std::uint32_t r4, std::uint32_t r5, std::uint32_t r6, std::uint32_t r7) {
    std::uint32_t r[8] = {r4, r5, r6, r7, 0, 0, 0, 0};
    if (__builtin_expect(g_stack_args_set, 0)) {  // (a call by interpreted code: the SH-2 stack is there)
        g_stack_args_set = false;
        for (int i = 0; i < 4; ++i) r[4 + i] = g_stack_args[i];
    }
    return invoke(F, r, std::make_index_sequence<arity(F)>{});
}

// A function that is not ported, called through its address: all four registers (its declaration may not name them).
template <std::uint32_t Address>
std::uint32_t stub_thunk(std::uint32_t r4, std::uint32_t r5, std::uint32_t r6, std::uint32_t r7) {
    std::uint32_t r[8] = {r4, r5, r6, r7};
    int n = 4;
    if (g_stack_args_set) {
        g_stack_args_set = false;
        for (; n < 8; ++n) r[n] = g_stack_args[n - 4];
    }
    return sh2_run(Address, r, n);
}

template <class R, class... A>
constexpr bool in_r0(R (*)(A...)) { return !std::is_class_v<R> || IsPtr<R>::value; }

}  // namespace

void register_ported(sat::Machine& m) {
#define SPE_CODE(address, fn)                   \
    m.register_code(address, &thunk<&fn>, #fn); \
    if constexpr (!in_r0(&fn)) sh2_interpret(address);
#define SPE_STUB(address, fn)                          \
    m.register_code(address, &stub_thunk<address>, #fn); \
    sh2_interpret(address);
#include "registry.inc"  // generated into the build tree (src/game/CMakeLists.txt)
#undef SPE_CODE
    sh2_interpret_unusual(m);
#undef SPE_STUB
}

std::uint32_t call(std::uint32_t address, std::uint32_t r4, std::uint32_t r5, std::uint32_t r6, std::uint32_t r7) {
    return sat::machine().call(address, r4, r5, r6, r7);
}

void unported(std::uint32_t address) {
    char buf[96];
    std::snprintf(buf, sizeof buf, "reached unported function f_%08x (field %llu)", address,
                  static_cast<unsigned long long>(sat::machine().field));
    sat::fatal(buf);
}

}  // namespace spe::game
