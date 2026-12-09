#include "jit_arm.hpp"
#if REGML_DSI
#include "bit_cast.hpp"
#include "interpreter.hpp"
#include <array>
#include <cstring>
#include <nds.h>
#include <vector>

namespace regml {

namespace {

constexpr std::size_t kJitCodeWords = 48 * 1024; // 192 KiB executable buffer
alignas(32) std::uint32_t s_jit_buf[kJitCodeWords];
std::size_t s_jit_cursor = 0;

struct CompiledEntry {
    int code = -1;
    std::size_t instr_count = 0;
    DsiJitFn fn = nullptr;
    bool attempted = false;
};
std::vector<CompiledEntry> s_compiled_entries;

enum Cond : std::uint32_t {
    kEq = 0x0,
    kNe = 0x1,
    kGe = 0xA,
    kLt = 0xB,
    kGt = 0xC,
    kLe = 0xD,
    kAl = 0xE,
    kVc = 0x7,
};

struct ArmEmitter {
    std::uint32_t *base = nullptr;
    std::size_t capacity = 0;
    std::size_t count = 0;
    bool overflow = false;

    void emit(std::uint32_t word) noexcept {
        if (count < capacity) {
            base[count++] = word;
        } else {
            overflow = true;
        }
    }

    [[nodiscard]] std::size_t pos() const noexcept { return count; }

    void emit_mov_reg(int rd, int rm, Cond c = kAl) noexcept {
        emit((static_cast<std::uint32_t>(c) << 28) | 0x01A00000U | (static_cast<std::uint32_t>(rd) << 12) |
             static_cast<std::uint32_t>(rm));
    }

    void emit_mov_imm8(int rd, std::uint8_t imm, Cond c = kAl) noexcept {
        emit((static_cast<std::uint32_t>(c) << 28) | 0x03A00000U | (static_cast<std::uint32_t>(rd) << 12) |
             imm);
    }

    void emit_orr_imm_rot(int rd, int rn, std::uint8_t imm, std::uint8_t rot4, Cond c = kAl) noexcept {
        emit((static_cast<std::uint32_t>(c) << 28) | 0x03800000U | (static_cast<std::uint32_t>(rn) << 16) |
             (static_cast<std::uint32_t>(rd) << 12) | (static_cast<std::uint32_t>(rot4) << 8) | imm);
    }

    void emit_imm32(int rd, std::uint32_t val) noexcept {
        emit_mov_imm8(rd, static_cast<std::uint8_t>(val & 0xFFU));
        if (val & 0x0000FF00U)
            emit_orr_imm_rot(rd, rd, static_cast<std::uint8_t>((val >> 8) & 0xFFU), 12);
        if (val & 0x00FF0000U)
            emit_orr_imm_rot(rd, rd, static_cast<std::uint8_t>((val >> 16) & 0xFFU), 8);
        if (val & 0xFF000000U)
            emit_orr_imm_rot(rd, rd, static_cast<std::uint8_t>((val >> 24) & 0xFFU), 4);
    }

    void emit_ldr_off(int rd, int rn, int off) noexcept {
        if (off >= 0) {
            emit(0xE5900000U | (static_cast<std::uint32_t>(rn) << 16) |
                 (static_cast<std::uint32_t>(rd) << 12) | (static_cast<std::uint32_t>(off) & 0xFFFU));
        } else {
            emit(0xE5100000U | (static_cast<std::uint32_t>(rn) << 16) |
                 (static_cast<std::uint32_t>(rd) << 12) | (static_cast<std::uint32_t>(-off) & 0xFFFU));
        }
    }

    void emit_str_off(int rd, int rn, int off) noexcept {
        if (off >= 0) {
            emit(0xE5800000U | (static_cast<std::uint32_t>(rn) << 16) |
                 (static_cast<std::uint32_t>(rd) << 12) | (static_cast<std::uint32_t>(off) & 0xFFFU));
        } else {
            emit(0xE5000000U | (static_cast<std::uint32_t>(rn) << 16) |
                 (static_cast<std::uint32_t>(rd) << 12) | (static_cast<std::uint32_t>(-off) & 0xFFFU));
        }
    }

    void emit_str_post(int rd, int rn, int off) noexcept {
        emit(0xE4800000U | (static_cast<std::uint32_t>(rn) << 16) | (static_cast<std::uint32_t>(rd) << 12) |
             (static_cast<std::uint32_t>(off) & 0xFFFU));
    }

    void emit_add_imm(int rd, int rn, std::uint8_t imm) noexcept {
        emit(0xE2800000U | (static_cast<std::uint32_t>(rn) << 16) | (static_cast<std::uint32_t>(rd) << 12) |
             imm);
    }

    void emit_sub_imm(int rd, int rn, std::uint8_t imm, Cond c = kAl) noexcept {
        emit((static_cast<std::uint32_t>(c) << 28) | 0x02400000U | (static_cast<std::uint32_t>(rn) << 16) |
             (static_cast<std::uint32_t>(rd) << 12) | imm);
    }

    void emit_adds(int rd, int rn, int rm) noexcept {
        emit(0xE0900000U | (static_cast<std::uint32_t>(rn) << 16) | (static_cast<std::uint32_t>(rd) << 12) |
             static_cast<std::uint32_t>(rm));
    }

    void emit_subs(int rd, int rn, int rm) noexcept {
        emit(0xE0500000U | (static_cast<std::uint32_t>(rn) << 16) | (static_cast<std::uint32_t>(rd) << 12) |
             static_cast<std::uint32_t>(rm));
    }

    void emit_cmp_reg(int rn, int rm, Cond c = kAl) noexcept {
        emit((static_cast<std::uint32_t>(c) << 28) | 0x01500000U | (static_cast<std::uint32_t>(rn) << 16) |
             static_cast<std::uint32_t>(rm));
    }

    void emit_cmp_imm8(int rn, std::uint8_t imm, Cond c = kAl) noexcept {
        emit((static_cast<std::uint32_t>(c) << 28) | 0x03500000U | (static_cast<std::uint32_t>(rn) << 16) |
             imm);
    }

    void emit_and_reg(int rd, int rn, int rm, Cond c = kAl) noexcept {
        emit((static_cast<std::uint32_t>(c) << 28) | 0x00000000U | (static_cast<std::uint32_t>(rn) << 16) |
             (static_cast<std::uint32_t>(rd) << 12) | static_cast<std::uint32_t>(rm));
    }

    void emit_smull(int rlo, int rhi, int rn, int rm) noexcept {
        emit(0xE0C00090U | (static_cast<std::uint32_t>(rhi) << 16) | (static_cast<std::uint32_t>(rlo) << 12) |
             (static_cast<std::uint32_t>(rm) << 8) | static_cast<std::uint32_t>(rn));
    }

    void emit_asr31(int rd, int rm) noexcept {
        emit(0xE1A00FC0U | (static_cast<std::uint32_t>(rd) << 12) | static_cast<std::uint32_t>(rm));
    }

    void emit_blx_reg(int rm) noexcept { emit(0xE12FFF30U | static_cast<std::uint32_t>(rm)); }

    std::size_t emit_branch_placeholder(Cond c = kAl) noexcept {
        const std::size_t idx = count;
        emit((static_cast<std::uint32_t>(c) << 28) | 0x0A000000U);
        return idx;
    }

    void patch_branch(std::size_t branch_idx, std::size_t target_idx) noexcept {
        if (branch_idx >= capacity)
            return;
        const std::int32_t rel = static_cast<std::int32_t>(target_idx) - static_cast<std::int32_t>(branch_idx + 2);
        base[branch_idx] = (base[branch_idx] & 0xFF000000U) | (static_cast<std::uint32_t>(rel) & 0x00FFFFFFU);
    }

    template <typename Fn>
    void emit_call_helper_1(Fn fn_ptr) noexcept {
        // st is in r4; sync r5 -> st->sp, call fn(r4), reload r5
        emit_str_off(5, 4, 0);
        emit_mov_reg(0, 4);
        emit_imm32(12, static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(fn_ptr)));
        emit_blx_reg(12);
        emit_ldr_off(5, 4, 0);
    }

    template <typename Fn>
    void emit_call_helper_2(Fn fn_ptr, std::uint32_t arg1) noexcept {
        emit_str_off(5, 4, 0);
        emit_mov_reg(0, 4);
        emit_imm32(1, arg1);
        emit_imm32(12, static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(fn_ptr)));
        emit_blx_reg(12);
        emit_ldr_off(5, 4, 0);
    }
};

constexpr std::uint32_t kInt32Hi = 0xFFF80001U;
constexpr std::uint32_t kImmHi = 0xFFF80000U;
constexpr std::uint32_t kPrefixMask = 0xFFF80000U;
constexpr std::uint32_t kTagMask = 0x00070000U;

bool is_supported_program(const Program &program) noexcept {
    if (program.instructions.empty() || program.instructions.size() > 4096)
        return false;
    for (const auto &ins : program.instructions) {
        switch (ins.opcode()) {
        case Opcode::push_i:
        case Opcode::push:
        case Opcode::push_local:
        case Opcode::push_global:
        case Opcode::push_builtin:
            if (ins.type1 == DataType::variable && ins.symbol_id == Instruction::no_symbol)
                return false;
            if (ins.type1 != DataType::variable &&
                !(ins.type1 == DataType::string && ins.has_reference()) &&
                ins.immediate_kind != Instruction::ImmediateKind::int32 &&
                ins.immediate_kind != Instruction::ImmediateKind::real64 &&
                ins.immediate_kind != Instruction::ImmediateKind::real32) {
                return false;
            }
            break;
        case Opcode::pop:
            if (ins.type1 == DataType::int16 || ins.symbol_id == Instruction::no_symbol)
                return false;
            break;
        case Opcode::popz:
        case Opcode::conv:
        case Opcode::add:
        case Opcode::sub:
        case Opcode::mul:
        case Opcode::div:
        case Opcode::cmp:
        case Opcode::neg:
        case Opcode::bit_not:
        case Opcode::call:
        case Opcode::ret:
        case Opcode::exit:
            break;
        case Opcode::dup:
            if (ins.extra() != 0 || ((ins.word >> 8) & 0xff) != 0)
                return false;
            break;
        case Opcode::branch:
        case Opcode::branch_true:
        case Opcode::branch_false:
            if (!ins.has_branch_target())
                return false;
            break;
        default:
            return false;
        }
    }
    return true;
}

} // namespace

DsiJitFn dsi_jit_compile(int code,
                         const Program &program,
                         const DsiJitHelpers &helpers) noexcept {
    if (code < 0)
        return nullptr;
    const auto cidx = static_cast<std::size_t>(code);
    if (cidx >= s_compiled_entries.size())
        s_compiled_entries.resize(cidx + 1);
    auto &entry = s_compiled_entries[cidx];
    const auto n = program.instructions.size();
    if (entry.attempted && entry.code == code && entry.instr_count == n)
        return entry.fn;

    entry.code = code;
    entry.instr_count = n;
    entry.attempted = true;
    entry.fn = nullptr;

    if (!is_supported_program(program))
        return nullptr;
    if (s_jit_cursor + 64 >= kJitCodeWords)
        return nullptr;

    ArmEmitter e{s_jit_buf + s_jit_cursor, kJitCodeWords - s_jit_cursor, 0, false};
    std::vector<std::size_t> instr_arm_pos(n + 1, 0);
    struct PendingBranch {
        std::size_t arm_idx;
        std::size_t target_instr;
    };
    std::vector<PendingBranch> pending_branches;
    std::vector<std::size_t> epilogue_branches;

    // Prologue: STMFD sp!, {r4, r5, r6, r7, r8, lr}
    e.emit(0xE92D41F0U);
    e.emit_mov_reg(4, 0);       // r4 = DsiJitState*
    e.emit_ldr_off(5, 4, 0);    // r5 = st->sp

    auto emit_check_error = [&]() {
        e.emit_ldr_off(0, 4, 56);
        e.emit_cmp_imm8(0, 0);
        epilogue_branches.push_back(e.emit_branch_placeholder(kNe));
    };

    auto emit_ret_epilogue = [&]() {
        e.emit_ldr_off(0, 5, -8);
        e.emit_ldr_off(1, 5, -4);
        e.emit_sub_imm(5, 5, 8);
        e.emit_str_off(0, 4, 48);
        e.emit_str_off(1, 4, 52);
        e.emit_str_off(5, 4, 0);
        e.emit_mov_imm8(0, 1);
        e.emit(0xE8BD81F0U); // LDMFD sp!, {r4, r5, r6, r7, r8, pc}
    };

    for (std::size_t i = 0; i < n; ++i) {
        instr_arm_pos[i] = e.pos();
        const auto &ins = program.instructions[i];
        const auto op = ins.opcode();
        switch (op) {
        case Opcode::push_i:
        case Opcode::push:
        case Opcode::push_local:
        case Opcode::push_global:
        case Opcode::push_builtin:
            if (ins.type1 == DataType::variable) {
                e.emit_call_helper_2(helpers.var_read, static_cast<std::uint32_t>(i));
                emit_check_error();
            } else if (ins.type1 == DataType::string && ins.has_reference()) {
                e.emit_call_helper_2(helpers.push_str, ins.reference_value());
                emit_check_error();
            } else if (ins.immediate_kind == Instruction::ImmediateKind::int32) {
                e.emit_imm32(0, static_cast<std::uint32_t>(ins.immediate_i32()));
                e.emit_imm32(1, kInt32Hi);
                e.emit_str_post(0, 5, 4);
                e.emit_str_post(1, 5, 4);
            } else {
                const double dv = ins.immediate_real();
                const std::uint64_t bits = std::isnan(dv) ? Value::kCanonicalNaN : bit_cast<std::uint64_t>(dv);
                e.emit_imm32(0, static_cast<std::uint32_t>(bits & 0xFFFFFFFFULL));
                e.emit_imm32(1, static_cast<std::uint32_t>(bits >> 32));
                e.emit_str_post(0, 5, 4);
                e.emit_str_post(1, 5, 4);
            }
            break;

        case Opcode::pop:
            e.emit_call_helper_2(helpers.var_write, static_cast<std::uint32_t>(i));
            emit_check_error();
            break;

        case Opcode::popz: {
            e.emit_ldr_off(0, 5, -8);
            e.emit_ldr_off(1, 5, -4);
            e.emit_sub_imm(5, 5, 8);
            e.emit_imm32(6, kPrefixMask);
            e.emit_and_reg(7, 1, 6);
            e.emit_cmp_reg(7, 6);
            const std::size_t skip1 = e.emit_branch_placeholder(kNe);
            e.emit_imm32(6, kTagMask);
            e.emit_and_reg(7, 1, 6);
            e.emit_cmp_imm8(7, 0);
            const std::size_t skip2 = e.emit_branch_placeholder(kEq);
            e.emit_imm32(12, static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(helpers.release)));
            e.emit_blx_reg(12);
            const std::size_t done = e.pos();
            e.patch_branch(skip1, done);
            e.patch_branch(skip2, done);
            break;
        }

        case Opcode::dup: {
            e.emit_ldr_off(0, 5, -8);
            e.emit_ldr_off(1, 5, -4);
            e.emit_str_post(0, 5, 4);
            e.emit_str_post(1, 5, 4);
            e.emit_imm32(6, kPrefixMask);
            e.emit_and_reg(7, 1, 6);
            e.emit_cmp_reg(7, 6);
            const std::size_t skip1 = e.emit_branch_placeholder(kNe);
            e.emit_imm32(6, kTagMask);
            e.emit_and_reg(7, 1, 6);
            e.emit_cmp_imm8(7, 0);
            const std::size_t skip2 = e.emit_branch_placeholder(kEq);
            e.emit_imm32(12, static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(helpers.retain)));
            e.emit_blx_reg(12);
            const std::size_t done = e.pos();
            e.patch_branch(skip1, done);
            e.patch_branch(skip2, done);
            break;
        }

        case Opcode::add:
        case Opcode::sub:
        case Opcode::mul:
        case Opcode::cmp: {
            // Peek left [r5-16], right [r5-8]; keep on stack in case slow-path is needed
            e.emit_ldr_off(0, 5, -16);
            e.emit_ldr_off(1, 5, -12);
            e.emit_ldr_off(2, 5, -8);
            e.emit_ldr_off(3, 5, -4);
            e.emit_imm32(6, kInt32Hi);
            e.emit_cmp_reg(1, 6);
            const std::size_t slow1 = e.emit_branch_placeholder(kNe);
            e.emit_cmp_reg(3, 6);
            const std::size_t slow2 = e.emit_branch_placeholder(kNe);

            std::size_t slow_ovf = std::numeric_limits<std::size_t>::max();
            if (op == Opcode::add) {
                e.emit_adds(0, 0, 2);
                slow_ovf = e.emit_branch_placeholder(kVc);
                if (slow_ovf < e.capacity)
                    e.base[slow_ovf] = (0x6U << 28) | 0x0A000000U; // BVS slow
                e.emit_sub_imm(5, 5, 8);
                e.emit_str_off(0, 5, -8);
                e.emit_str_off(6, 5, -4);
            } else if (op == Opcode::sub) {
                e.emit_subs(0, 0, 2);
                slow_ovf = e.emit_branch_placeholder(kAl);
                if (slow_ovf < e.capacity)
                    e.base[slow_ovf] = (0x6U << 28) | 0x0A000000U; // BVS slow
                e.emit_sub_imm(5, 5, 8);
                e.emit_str_off(0, 5, -8);
                e.emit_str_off(6, 5, -4);
            } else if (op == Opcode::mul) {
                e.emit_smull(6, 7, 0, 2);
                e.emit_asr31(8, 6);
                e.emit_cmp_reg(7, 8);
                slow_ovf = e.emit_branch_placeholder(kNe);
                e.emit_imm32(7, kInt32Hi);
                e.emit_sub_imm(5, 5, 8);
                e.emit_str_off(6, 5, -8);
                e.emit_str_off(7, 5, -4);
            } else { // cmp
                Cond c_true = kAl;
                switch (ins.comparison()) {
                case 1: c_true = kLt; break;
                case 2: c_true = kLe; break;
                case 3: c_true = kEq; break;
                case 4: c_true = kNe; break;
                case 5: c_true = kGe; break;
                case 6: c_true = kGt; break;
                default: return nullptr;
                }
                e.emit_cmp_reg(0, 2);
                e.emit_mov_imm8(0, 1);         // kImmFalse lo
                e.emit_mov_imm8(0, 2, c_true); // kImmTrue lo
                e.emit_imm32(1, kImmHi);
                e.emit_sub_imm(5, 5, 8);
                e.emit_str_off(0, 5, -8);
                e.emit_str_off(1, 5, -4);
            }
            const std::size_t done = e.emit_branch_placeholder(kAl);
            const std::size_t slow_target = e.pos();
            e.patch_branch(slow1, slow_target);
            e.patch_branch(slow2, slow_target);
            if (slow_ovf != std::numeric_limits<std::size_t>::max())
                e.patch_branch(slow_ovf, slow_target);
            e.emit_call_helper_2(helpers.binop, static_cast<std::uint32_t>(i));
            emit_check_error();
            e.patch_branch(done, e.pos());
            break;
        }

        case Opcode::div:
            e.emit_call_helper_2(helpers.binop, static_cast<std::uint32_t>(i));
            emit_check_error();
            break;

        case Opcode::neg:
        case Opcode::bit_not:
            e.emit_call_helper_2(helpers.unop, static_cast<std::uint32_t>(i));
            emit_check_error();
            break;

        case Opcode::conv:
            e.emit_call_helper_2(helpers.conv, static_cast<std::uint32_t>(i));
            emit_check_error();
            break;

        case Opcode::call:
            e.emit_call_helper_2(helpers.call, static_cast<std::uint32_t>(i));
            emit_check_error();
            break;

        case Opcode::branch: {
            const auto target = program.instruction_at(ins.branch_target_value());
            if (!target)
                return nullptr;
            pending_branches.push_back({e.emit_branch_placeholder(kAl), *target});
            break;
        }

        case Opcode::branch_true:
        case Opcode::branch_false: {
            const auto target = program.instruction_at(ins.branch_target_value());
            if (!target)
                return nullptr;
            e.emit_call_helper_1(helpers.truthy);
            e.emit_cmp_imm8(0, 0);
            pending_branches.push_back(
                {e.emit_branch_placeholder(op == Opcode::branch_true ? kNe : kEq), *target});
            break;
        }

        case Opcode::ret:
            emit_ret_epilogue();
            break;

        case Opcode::exit:
            e.emit_imm32(0, 0);
            e.emit_imm32(1, kInt32Hi);
            e.emit_str_off(0, 4, 48);
            e.emit_str_off(1, 4, 52);
            e.emit_str_off(5, 4, 0);
            e.emit_mov_imm8(0, 1);
            e.emit(0xE8BD81F0U);
            break;

        default:
            return nullptr;
        }
        if (e.overflow)
            return nullptr;
    }

    // Fallthrough end of program -> return int32(0)
    instr_arm_pos[n] = e.pos();
    e.emit_imm32(0, 0);
    e.emit_imm32(1, kInt32Hi);
    e.emit_str_off(0, 4, 48);
    e.emit_str_off(1, 4, 52);
    e.emit_str_off(5, 4, 0);
    e.emit_mov_imm8(0, 1);
    e.emit(0xE8BD81F0U);

    // Error epilogue (returns 0)
    const std::size_t err_epilogue = e.pos();
    e.emit_str_off(5, 4, 0);
    e.emit_mov_imm8(0, 0);
    e.emit(0xE8BD81F0U);

    if (e.overflow)
        return nullptr;

    for (const auto &pb : pending_branches)
        e.patch_branch(pb.arm_idx, instr_arm_pos[pb.target_instr]);
    for (const auto eb : epilogue_branches)
        e.patch_branch(eb, err_epilogue);

    const std::size_t aligned_words = (e.count + 7U) & ~std::size_t{7U};
    if (s_jit_cursor + aligned_words > kJitCodeWords)
        return nullptr;

    DC_FlushRange(e.base, e.count * sizeof(std::uint32_t));
    IC_InvalidateRange(e.base, e.count * sizeof(std::uint32_t));

    s_jit_cursor += aligned_words;
    entry.fn = reinterpret_cast<DsiJitFn>(e.base);
    return entry.fn;
}

} // namespace regml
#endif
