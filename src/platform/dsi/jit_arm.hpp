#pragma once
#if REGML_DSI
#include "decoder.hpp"
#include <cstdint>

namespace regml {

struct DsiJitState {
    std::uint64_t *sp = nullptr;        // +0
    std::uint64_t *sp_base = nullptr;   // +4
    std::uint64_t *sp_limit = nullptr;  // +8
    void *impl = nullptr;               // +12
    const void *self = nullptr;         // +16
    const void *other = nullptr;        // +20
    const void *struct_self = nullptr;  // +24
    void *scratch = nullptr;            // +28
    const Program *program = nullptr;   // +32
    const void *exec_meta = nullptr;    // +36
    std::uint32_t var_gen = 0;          // +40
    int code = -1;                      // +44
    std::uint64_t ret_bits = 0;         // +48
    std::uint32_t had_error = 0;        // +56
};

struct DsiJitHelpers {
    void (*var_read)(DsiJitState *st, std::uint32_t instr_idx);
    void (*var_write)(DsiJitState *st, std::uint32_t instr_idx);
    void (*push_str)(DsiJitState *st, std::uint32_t ref_val);
    void (*binop)(DsiJitState *st, std::uint32_t instr_idx);
    void (*unop)(DsiJitState *st, std::uint32_t instr_idx);
    void (*conv)(DsiJitState *st, std::uint32_t instr_idx);
    void (*call)(DsiJitState *st, std::uint32_t instr_idx);
    std::uint32_t (*truthy)(DsiJitState *st);
    void (*retain)(std::uint32_t lo, std::uint32_t hi);
    void (*release)(std::uint32_t lo, std::uint32_t hi);
};

using DsiJitFn = int (*)(DsiJitState *st);

// Compiles `program` to native ARMv5TE code if all opcodes are supported and buffer space allows.
// Returns nullptr if the program should use the C++ interpreter fallback.
[[nodiscard]] DsiJitFn dsi_jit_compile(int code,
                                       const Program &program,
                                       const DsiJitHelpers &helpers) noexcept;

} // namespace regml
#endif
