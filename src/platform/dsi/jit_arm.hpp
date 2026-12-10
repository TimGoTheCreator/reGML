#pragma once
#if REGML_DSI
#include "decoder.hpp"
#include <cstdint>

namespace regml {

struct DsiJitHelpers;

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
    std::uint32_t arg_count = 0;        // +60
    const DsiJitHelpers *helpers = nullptr; // +64
    void *var_cache = nullptr;          // +68
    const void *locals_ptr = nullptr;   // +72
    const void *globals_ptr = nullptr;  // +76
    const void *self_vars_ptr = nullptr;// +80
    std::uint32_t shared_gen = 0;       // +84
    std::uint32_t engine_size = 0;      // +88
};

struct DsiJitHelpers {
    void (*var_read)(DsiJitState *st, std::uint32_t instr_idx);       // +0
    void (*var_write)(DsiJitState *st, std::uint32_t instr_idx);      // +4
    void (*push_str)(DsiJitState *st, std::uint32_t ref_val);         // +8
    void (*binop)(DsiJitState *st, std::uint32_t instr_idx);          // +12
    void (*unop)(DsiJitState *st, std::uint32_t instr_idx);           // +16
    void (*conv)(DsiJitState *st, std::uint32_t instr_idx);           // +20
    void (*call)(DsiJitState *st, std::uint32_t instr_idx);           // +24
    std::uint32_t (*truthy)(DsiJitState *st);                         // +28
    void (*retain)(std::uint32_t lo, std::uint32_t hi);               // +32
    void (*release)(std::uint32_t lo, std::uint32_t hi);              // +36
};

using DsiJitFn = int (*)(DsiJitState *st);

// Compiles `program` to native ARMv5TE code if all opcodes are supported and buffer space allows.
// Returns nullptr if the program should use the C++ interpreter fallback.
[[nodiscard]] DsiJitFn dsi_jit_compile(int code,
                                       const Program &program,
                                       std::size_t entry_instr,
                                       const DsiJitHelpers &helpers) noexcept;
[[nodiscard]] std::size_t dsi_jit_used_bytes() noexcept;
[[nodiscard]] bool dsi_jit_is_compiled(int code) noexcept;
[[nodiscard]] int dsi_jit_status(int code) noexcept;

} // namespace regml
#endif
