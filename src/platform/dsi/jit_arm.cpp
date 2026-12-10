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

constexpr std::size_t kJitCodeWords = 56 * 1024; // 224 KiB executable buffer
alignas(32) std::uint32_t s_jit_buf[kJitCodeWords];
std::size_t s_jit_cursor = 0;
std::uint32_t *s_var_read_thunk = nullptr;

struct CompiledEntry {
    int code = -1;
    std::size_t instr_count = 0;
    std::size_t entry_instr = 0;
    DsiJitFn fn = nullptr;
    std::uint16_t hits = 0;
    int status = 0; // 0=not_seen, 1=ok, 2=warmup, 3=unsupported, 4=buf_full, 5=bad_branch, 6=bad_cmp, 7=overflow
    bool attempted = false;
};
constexpr std::size_t kJitCacheSlots = 512; // 8 KiB static open-addressed cache
std::array<CompiledEntry, kJitCacheSlots> s_compiled_cache{};

CompiledEntry *find_or_alloc_entry(int code, std::size_t instr_count, std::size_t entry_instr) noexcept {
    const std::size_t key = static_cast<std::size_t>(code) ^ (entry_instr * 1315423911U);
    const std::size_t start = (key * 2654435761U) & (kJitCacheSlots - 1U);
    for (std::size_t probe = 0; probe < kJitCacheSlots; ++probe) {
        auto &slot = s_compiled_cache[(start + probe) & (kJitCacheSlots - 1U)];
        if (slot.code == code && slot.instr_count == instr_count && slot.entry_instr == entry_instr)
            return &slot;
        if (slot.code < 0)
            return &slot;
    }
    return nullptr;
}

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

    void emit_add_reg(int rd, int rn, int rm) noexcept {
        emit(0xE0800000U | (static_cast<std::uint32_t>(rn) << 16) | (static_cast<std::uint32_t>(rd) << 12) |
             static_cast<std::uint32_t>(rm));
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

    void emit_orr_reg(int rd, int rn, int rm, Cond c = kAl) noexcept {
        emit((static_cast<std::uint32_t>(c) << 28) | 0x01800000U | (static_cast<std::uint32_t>(rn) << 16) |
             (static_cast<std::uint32_t>(rd) << 12) | static_cast<std::uint32_t>(rm));
    }

    void emit_eor_reg(int rd, int rn, int rm, Cond c = kAl) noexcept {
        emit((static_cast<std::uint32_t>(c) << 28) | 0x00200000U | (static_cast<std::uint32_t>(rn) << 16) |
             (static_cast<std::uint32_t>(rd) << 12) | static_cast<std::uint32_t>(rm));
    }

    void emit_eor_imm_rot(int rd, int rn, std::uint8_t imm, std::uint8_t rot4, Cond c = kAl) noexcept {
        emit((static_cast<std::uint32_t>(c) << 28) | 0x02200000U | (static_cast<std::uint32_t>(rn) << 16) |
             (static_cast<std::uint32_t>(rd) << 12) | (static_cast<std::uint32_t>(rot4) << 8) | imm);
    }

    void emit_mvn_reg(int rd, int rm, Cond c = kAl) noexcept {
        emit((static_cast<std::uint32_t>(c) << 28) | 0x01E00000U | (static_cast<std::uint32_t>(rd) << 12) |
             static_cast<std::uint32_t>(rm));
    }

    void emit_rsbs_imm0(int rd, int rn) noexcept {
        emit(0xE2700000U | (static_cast<std::uint32_t>(rn) << 16) | (static_cast<std::uint32_t>(rd) << 12));
    }

    void emit_tst_imm_rot(int rn, std::uint8_t imm, std::uint8_t rot4 = 0) noexcept {
        emit(0xE3100000U | (static_cast<std::uint32_t>(rn) << 16) | (static_cast<std::uint32_t>(rot4) << 8) | imm);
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

    void emit_call_helper_slot_1(int helper_off) noexcept {
        // st is in r4; sync r5 -> st->sp, call st->helpers[helper_off](r4), reload r5
        emit_str_off(5, 4, 0);
        emit_mov_reg(0, 4);
        emit_ldr_off(12, 4, 64);
        emit_ldr_off(12, 12, helper_off);
        emit_blx_reg(12);
        emit_ldr_off(5, 4, 0);
    }

    void emit_call_helper_slot_2(int helper_off, std::uint32_t arg1) noexcept {
        emit_str_off(5, 4, 0);
        emit_mov_reg(0, 4);
        emit_imm32(1, arg1);
        emit_ldr_off(12, 4, 64);
        emit_ldr_off(12, 12, helper_off);
        emit_blx_reg(12);
        emit_ldr_off(5, 4, 0);
    }

    void emit_call_raw_slot(int helper_off) noexcept {
        emit_ldr_off(12, 4, 64);
        emit_ldr_off(12, 12, helper_off);
        emit_blx_reg(12);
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
        case Opcode::rem:
        case Opcode::mod:
        case Opcode::bit_and:
        case Opcode::bit_or:
        case Opcode::bit_xor:
        case Opcode::shl:
        case Opcode::shr:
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

void ensure_var_read_thunk() noexcept {
    if (s_var_read_thunk)
        return;
    ArmEmitter e{s_jit_buf + s_jit_cursor, kJitCodeWords - s_jit_cursor, 0, false};
    s_var_read_thunk = e.base;
    e.emit(0xE20030FFU); // AND r3, r0, #255
    e.emit(0xE0833103U); // ADD r3, r3, r3, LSL #2
    e.emit_ldr_off(6, 4, 68);
    e.emit(0xE0863103U); // ADD r3, r6, r3, LSL #2
    e.emit_ldr_off(6, 3, 8);
    e.emit_cmp_reg(6, 0);
    const std::size_t slow1 = e.emit_branch_placeholder(kNe);
    e.emit_ldr_off(6, 3, 4);
    e.emit_cmp_imm8(6, 0);
    const std::size_t slow2 = e.emit_branch_placeholder(kEq);

    e.emit(0xE3710007U); // CMN r1, #7
    const std::size_t not_local = e.emit_branch_placeholder(kNe);
    e.emit_ldr_off(7, 3, 12);
    e.emit_ldr_off(8, 4, 40);
    e.emit_cmp_reg(7, 8);
    const std::size_t slow3 = e.emit_branch_placeholder(kNe);
    e.emit_ldr_off(7, 3, 0);
    e.emit_ldr_off(8, 4, 72);
    e.emit_cmp_reg(7, 8);
    const std::size_t slow4 = e.emit_branch_placeholder(kNe);
    const std::size_t hit_local = e.emit_branch_placeholder(kAl);

    e.patch_branch(not_local, e.pos());
    e.emit_ldr_off(7, 3, 12);
    e.emit_ldr_off(8, 4, 84);
    e.emit_cmp_reg(7, 8);
    const std::size_t slow5 = e.emit_branch_placeholder(kNe);
    e.emit_ldr_off(7, 3, 0);
    e.emit(0xE3710005U); // CMN r1, #5
    const std::size_t not_global = e.emit_branch_placeholder(kNe);
    e.emit_ldr_off(8, 4, 76);
    e.emit_cmp_reg(7, 8);
    const std::size_t slow6 = e.emit_branch_placeholder(kNe);
    const std::size_t hit_global = e.emit_branch_placeholder(kAl);

    e.patch_branch(not_global, e.pos());
    e.emit(0xE3710001U); // CMN r1, #1
    e.emit(0x13710006U); // CMNNE r1, #6
    const std::size_t slow7 = e.emit_branch_placeholder(kNe);
    e.emit_ldr_off(8, 4, 80);
    e.emit_cmp_imm8(8, 0);
    const std::size_t slow8 = e.emit_branch_placeholder(kEq);
    e.emit_cmp_reg(7, 8);
    const std::size_t slow9 = e.emit_branch_placeholder(kNe);
    e.emit_ldr_off(7, 3, 16);
    e.emit_ldr_off(8, 4, 88);
    e.emit_cmp_reg(7, 8);
    const std::size_t slow10 = e.emit_branch_placeholder(kNe);

    const std::size_t hit = e.pos();
    e.patch_branch(hit_local, hit);
    e.patch_branch(hit_global, hit);
    e.emit_ldr_off(7, 6, 0);
    e.emit_ldr_off(8, 6, 4);
    e.emit_and_reg(0, 8, 10);
    e.emit_cmp_reg(0, 10);
    const std::size_t push_ok = e.emit_branch_placeholder(kNe);
    e.emit_tst_imm_rot(8, 7, 8); // TST r8, #0x00070000 (any non-Imm boxed tag)
    const std::size_t slow11 = e.emit_branch_placeholder(kNe);

    e.patch_branch(push_ok, e.pos());
    e.emit_ldr_off(0, 4, 8);
    e.emit_cmp_reg(5, 0);
    const std::size_t slow12 = e.pos();
    e.emit(0x2A000000U); // BHS slow
    e.emit_str_post(7, 5, 4);
    e.emit_str_post(8, 5, 4);
    e.emit_mov_imm8(0, 0);
    e.emit(0xE12FFF1EU); // BX lr

    const std::size_t slow = e.pos();
    for (const auto idx : {slow1, slow2, slow3, slow4, slow5, slow6, slow7, slow8, slow9, slow10, slow11, slow12})
        e.patch_branch(idx, slow);
    e.emit(0xE52DE008U); // STR lr, [sp, #-8]!
    e.emit_str_off(5, 4, 0);
    e.emit_mov_reg(0, 4);
    e.emit_mov_reg(1, 2);
    e.emit_ldr_off(12, 4, 64);
    e.emit_ldr_off(12, 12, 0);
    e.emit_blx_reg(12);
    e.emit_ldr_off(5, 4, 0);
    e.emit_ldr_off(0, 4, 56);
    e.emit(0xE49DF008U); // LDR pc, [sp], #8

    const std::size_t aligned = (e.count + 7U) & ~std::size_t{7U};
    DC_FlushRange(e.base, e.count * sizeof(std::uint32_t));
    IC_InvalidateRange(e.base, e.count * sizeof(std::uint32_t));
    s_jit_cursor += aligned;
}

} // namespace

DsiJitFn dsi_jit_compile(int code,
                         const Program &program,
                         std::size_t entry_instr,
                         const DsiJitHelpers &helpers) noexcept {
    if (code < 0)
        return nullptr;
    const auto n = program.instructions.size();
    if (entry_instr >= n)
        return nullptr;
    CompiledEntry *entry_ptr = find_or_alloc_entry(code, n, entry_instr);
    if (!entry_ptr)
        return nullptr;
    auto &entry = *entry_ptr;
    if (entry.attempted)
        return entry.fn;
    if (entry.code != code || entry.instr_count != n || entry.entry_instr != entry_instr) {
        entry.code = code;
        entry.instr_count = n;
        entry.entry_instr = entry_instr;
        entry.hits = 0;
    }
    if (++entry.hits < 3) {
        entry.status = 2;
        return nullptr;
    }

    entry.attempted = true;
    entry.fn = nullptr;

    if (!is_supported_program(program)) {
        entry.status = 3;
        return nullptr;
    }
    if (s_jit_cursor + 128 >= kJitCodeWords) {
        entry.status = 4;
        return nullptr;
    }
    ensure_var_read_thunk();

    ArmEmitter e{s_jit_buf + s_jit_cursor, kJitCodeWords - s_jit_cursor, 0, false};
    static std::vector<std::size_t> instr_arm_pos;
    struct PendingBranch {
        std::size_t arm_idx;
        std::size_t target_instr;
    };
    static std::vector<PendingBranch> pending_branches;
    static std::vector<std::size_t> epilogue_branches;
    try {
        instr_arm_pos.assign(n + 1, 0);
        pending_branches.clear();
        epilogue_branches.clear();
    } catch (...) {
        entry.status = 8;
        return nullptr;
    }

    auto resolve_branch_target = [&](std::size_t off) -> std::optional<std::size_t> {
        if (off == program.byte_length)
            return n;
        return program.instruction_at(off);
    };

    // Prologue: STMFD sp!, {r4-r10, lr}; r9 = kInt32Hi, r10 = kImmHi/kPrefixMask
    e.emit(0xE92D47F0U);
    e.emit_mov_reg(4, 0);       // r4 = DsiJitState*
    e.emit_ldr_off(5, 4, 0);    // r5 = st->sp
    e.emit_imm32(9, kInt32Hi);
    e.emit_sub_imm(10, 9, 1);
    if (entry_instr > 0)
        pending_branches.push_back({e.emit_branch_placeholder(kAl), entry_instr});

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
        e.emit(0xE8BD87F0U); // LDMFD sp!, {r4-r10, pc}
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
                e.emit_call_helper_slot_2(0, static_cast<std::uint32_t>(i));
                emit_check_error();
            } else if (ins.type1 == DataType::string && ins.has_reference()) {
                e.emit_call_helper_slot_2(8, ins.reference_value());
                emit_check_error();
            } else if (ins.immediate_kind == Instruction::ImmediateKind::int32) {
                if (ins.symbol_id != Instruction::no_symbol) {
                    const std::uint64_t bits =
                        Value::kNanBoxPrefix | Value::kTagImm | Value::kImmFuncRefSubtag |
                        static_cast<std::uint32_t>(ins.symbol_id);
                    e.emit_imm32(0, static_cast<std::uint32_t>(bits & 0xFFFFFFFFULL));
                    e.emit_imm32(1, static_cast<std::uint32_t>(bits >> 32));
                } else {
                    e.emit_imm32(0, static_cast<std::uint32_t>(ins.immediate_i32()));
                    e.emit_str_post(0, 5, 4);
                    e.emit_str_post(9, 5, 4);
                    continue;
                }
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
            e.emit_call_helper_slot_2(4, static_cast<std::uint32_t>(i));
            emit_check_error();
            break;

        case Opcode::popz: {
            e.emit_ldr_off(0, 5, -8);
            e.emit_ldr_off(1, 5, -4);
            e.emit_sub_imm(5, 5, 8);
            e.emit_and_reg(7, 1, 10);
            e.emit_cmp_reg(7, 10);
            const std::size_t skip1 = e.emit_branch_placeholder(kNe);
            e.emit_imm32(6, kTagMask);
            e.emit_and_reg(7, 1, 6);
            e.emit_cmp_imm8(7, 0);
            const std::size_t skip2 = e.emit_branch_placeholder(kEq);
            e.emit_call_raw_slot(36);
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
            e.emit_and_reg(7, 1, 10);
            e.emit_cmp_reg(7, 10);
            const std::size_t skip1 = e.emit_branch_placeholder(kNe);
            e.emit_imm32(6, kTagMask);
            e.emit_and_reg(7, 1, 6);
            e.emit_cmp_imm8(7, 0);
            const std::size_t skip2 = e.emit_branch_placeholder(kEq);
            e.emit_call_raw_slot(32);
            const std::size_t done = e.pos();
            e.patch_branch(skip1, done);
            e.patch_branch(skip2, done);
            break;
        }

        case Opcode::add:
        case Opcode::sub:
        case Opcode::mul:
        case Opcode::bit_and:
        case Opcode::bit_or:
        case Opcode::bit_xor:
        case Opcode::cmp: {
            // Peek left [r5-16], right [r5-8]; keep on stack in case slow-path is needed
            e.emit_ldr_off(0, 5, -16);
            e.emit_ldr_off(1, 5, -12);
            e.emit_ldr_off(2, 5, -8);
            e.emit_ldr_off(3, 5, -4);
            e.emit_cmp_reg(1, 9);
            const std::size_t slow1 = e.emit_branch_placeholder(kNe);
            e.emit_cmp_reg(3, 9);
            const std::size_t slow2 = e.emit_branch_placeholder(kNe);

            std::size_t slow_ovf = std::numeric_limits<std::size_t>::max();
            if (op == Opcode::add) {
                e.emit_adds(0, 0, 2);
                slow_ovf = e.emit_branch_placeholder(kVc);
                if (slow_ovf < e.capacity)
                    e.base[slow_ovf] = (0x6U << 28) | 0x0A000000U; // BVS slow
                e.emit_sub_imm(5, 5, 8);
                e.emit_str_off(0, 5, -8);
                e.emit_str_off(9, 5, -4);
            } else if (op == Opcode::sub) {
                e.emit_subs(0, 0, 2);
                slow_ovf = e.emit_branch_placeholder(kAl);
                if (slow_ovf < e.capacity)
                    e.base[slow_ovf] = (0x6U << 28) | 0x0A000000U; // BVS slow
                e.emit_sub_imm(5, 5, 8);
                e.emit_str_off(0, 5, -8);
                e.emit_str_off(9, 5, -4);
            } else if (op == Opcode::mul) {
                e.emit_smull(6, 7, 0, 2);
                e.emit_asr31(8, 6);
                e.emit_cmp_reg(7, 8);
                slow_ovf = e.emit_branch_placeholder(kNe);
                e.emit_sub_imm(5, 5, 8);
                e.emit_str_off(6, 5, -8);
                e.emit_str_off(9, 5, -4);
            } else if (op == Opcode::bit_and || op == Opcode::bit_or || op == Opcode::bit_xor) {
                if (op == Opcode::bit_and)
                    e.emit_and_reg(0, 0, 2);
                else if (op == Opcode::bit_or)
                    e.emit_orr_reg(0, 0, 2);
                else
                    e.emit_eor_reg(0, 0, 2);
                e.emit_sub_imm(5, 5, 8);
                e.emit_str_off(0, 5, -8);
                e.emit_str_off(9, 5, -4);
            } else { // cmp
                Cond c_true = kAl;
                switch (ins.comparison()) {
                case 1: c_true = kLt; break;
                case 2: c_true = kLe; break;
                case 3: c_true = kEq; break;
                case 4: c_true = kNe; break;
                case 5: c_true = kGe; break;
                case 6: c_true = kGt; break;
                default:
                    entry.status = 6;
                    return nullptr;
                }
                e.emit_cmp_reg(0, 2);
                e.emit_mov_imm8(0, 1);         // kImmFalse lo
                e.emit_mov_imm8(0, 2, c_true); // kImmTrue lo
                e.emit_sub_imm(5, 5, 8);
                e.emit_str_off(0, 5, -8);
                e.emit_str_off(10, 5, -4);
            }
            const std::size_t done = e.emit_branch_placeholder(kAl);
            const std::size_t slow_target = e.pos();
            e.patch_branch(slow1, slow_target);
            e.patch_branch(slow2, slow_target);
            if (slow_ovf != std::numeric_limits<std::size_t>::max())
                e.patch_branch(slow_ovf, slow_target);
            e.emit_call_helper_slot_2(12, static_cast<std::uint32_t>(i));
            emit_check_error();
            e.patch_branch(done, e.pos());
            break;
        }

        case Opcode::div:
        case Opcode::rem:
        case Opcode::mod:
        case Opcode::shl:
        case Opcode::shr:
            e.emit_call_helper_slot_2(12, static_cast<std::uint32_t>(i));
            emit_check_error();
            break;

        case Opcode::neg: {
            e.emit_ldr_off(0, 5, -8);
            e.emit_ldr_off(1, 5, -4);
            e.emit_imm32(6, kInt32Hi);
            e.emit_cmp_reg(1, 6);
            const std::size_t not_int = e.emit_branch_placeholder(kNe);
            e.emit_rsbs_imm0(0, 0);
            const std::size_t int_ovf = e.emit_branch_placeholder(kAl);
            if (int_ovf < e.capacity)
                e.base[int_ovf] = (0x6U << 28) | 0x0A000000U; // BVS slow
            e.emit_str_off(0, 5, -8);
            const std::size_t done_int = e.emit_branch_placeholder(kAl);

            e.patch_branch(not_int, e.pos());
            e.emit_and_reg(7, 1, 10);
            e.emit_cmp_reg(7, 10);
            const std::size_t slow = e.emit_branch_placeholder(kEq);
            e.emit_eor_imm_rot(1, 1, 0x80, 4); // flip sign bit of IEEE-754 double
            e.emit_str_off(1, 5, -4);
            const std::size_t done_dbl = e.emit_branch_placeholder(kAl);

            const std::size_t slow_target = e.pos();
            e.patch_branch(int_ovf, slow_target);
            e.patch_branch(slow, slow_target);
            e.emit_call_helper_slot_2(16, static_cast<std::uint32_t>(i));
            emit_check_error();
            const std::size_t done = e.pos();
            e.patch_branch(done_int, done);
            e.patch_branch(done_dbl, done);
            break;
        }

        case Opcode::bit_not: {
            e.emit_ldr_off(0, 5, -8);
            e.emit_ldr_off(1, 5, -4);
            if (ins.type1 == DataType::boolean) {
                e.emit_imm32(6, kImmHi);
                e.emit_cmp_reg(1, 6);
                const std::size_t not_imm = e.emit_branch_placeholder(kNe);
                e.emit_cmp_imm8(0, 0);
                const std::size_t slow_mono = e.emit_branch_placeholder(kEq);
                e.emit_eor_reg(0, 0, 0); // placeholder replaced? No, use imm8 EOR!
                e.count--;
                e.emit_eor_imm_rot(0, 0, 3, 0);
                e.emit_str_off(0, 5, -8);
                const std::size_t done_bool = e.emit_branch_placeholder(kAl);

                e.patch_branch(not_imm, e.pos());
                e.emit_imm32(7, kInt32Hi);
                e.emit_cmp_reg(1, 7);
                const std::size_t slow_other = e.emit_branch_placeholder(kNe);
                e.emit_cmp_imm8(0, 0);
                e.emit_mov_imm8(0, 2);
                e.emit_mov_imm8(0, 1, kGt);
                e.emit_str_off(0, 5, -8);
                e.emit_str_off(6, 5, -4);
                const std::size_t done_int = e.emit_branch_placeholder(kAl);

                const std::size_t slow_target = e.pos();
                e.patch_branch(slow_mono, slow_target);
                e.patch_branch(slow_other, slow_target);
                e.emit_call_helper_slot_2(16, static_cast<std::uint32_t>(i));
                emit_check_error();
                const std::size_t done = e.pos();
                e.patch_branch(done_bool, done);
                e.patch_branch(done_int, done);
            } else {
                e.emit_imm32(6, kInt32Hi);
                e.emit_cmp_reg(1, 6);
                const std::size_t slow = e.emit_branch_placeholder(kNe);
                e.emit_mvn_reg(0, 0);
                e.emit_str_off(0, 5, -8);
                const std::size_t done = e.emit_branch_placeholder(kAl);
                e.patch_branch(slow, e.pos());
                e.emit_call_helper_slot_2(16, static_cast<std::uint32_t>(i));
                emit_check_error();
                e.patch_branch(done, e.pos());
            }
            break;
        }

        case Opcode::conv: {
            const auto t2 = ins.type2();
            if (ins.type1 == t2 || t2 == DataType::variable)
                break; // No-op conversion
            if (t2 == DataType::boolean) {
                e.emit_ldr_off(0, 5, -8);
                e.emit_ldr_off(1, 5, -4);
                e.emit_imm32(6, kImmHi);
                e.emit_cmp_reg(1, 6);
                const std::size_t not_imm = e.emit_branch_placeholder(kNe);
                e.emit_cmp_imm8(0, 0);
                const std::size_t already_bool = e.emit_branch_placeholder(kNe);
                e.emit_mov_imm8(0, 1); // monostate -> false
                e.emit_str_off(0, 5, -8);
                const std::size_t done_mono = e.emit_branch_placeholder(kAl);

                e.patch_branch(not_imm, e.pos());
                e.emit_imm32(7, kInt32Hi);
                e.emit_cmp_reg(1, 7);
                const std::size_t slow = e.emit_branch_placeholder(kNe);
                e.emit_cmp_imm8(0, 0);
                e.emit_mov_imm8(0, 1);
                e.emit_mov_imm8(0, 2, kGt);
                e.emit_str_off(0, 5, -8);
                e.emit_str_off(6, 5, -4);
                const std::size_t done_int = e.emit_branch_placeholder(kAl);

                e.patch_branch(slow, e.pos());
                e.emit_call_helper_slot_2(20, static_cast<std::uint32_t>(i));
                emit_check_error();
                const std::size_t done = e.pos();
                e.patch_branch(already_bool, done);
                e.patch_branch(done_mono, done);
                e.patch_branch(done_int, done);
            } else if (t2 == DataType::int32) {
                e.emit_ldr_off(0, 5, -8);
                e.emit_ldr_off(1, 5, -4);
                e.emit_imm32(6, kInt32Hi);
                e.emit_cmp_reg(1, 6);
                const std::size_t already_int = e.emit_branch_placeholder(kEq);
                e.emit_imm32(7, kImmHi);
                e.emit_cmp_reg(1, 7);
                const std::size_t not_imm = e.emit_branch_placeholder(kNe);
                e.emit_cmp_imm8(0, 0);
                const std::size_t slow_mono = e.emit_branch_placeholder(kEq);
                e.emit_sub_imm(0, 0, 1);
                e.emit_str_off(0, 5, -8);
                e.emit_str_off(6, 5, -4);
                const std::size_t done_bool = e.emit_branch_placeholder(kAl);

                const std::size_t slow_target = e.pos();
                e.patch_branch(not_imm, slow_target);
                e.patch_branch(slow_mono, slow_target);
                e.emit_call_helper_slot_2(20, static_cast<std::uint32_t>(i));
                emit_check_error();
                const std::size_t done = e.pos();
                e.patch_branch(already_int, done);
                e.patch_branch(done_bool, done);
            } else {
                e.emit_call_helper_slot_2(20, static_cast<std::uint32_t>(i));
                emit_check_error();
            }
            break;
        }

        case Opcode::call:
            e.emit_call_helper_slot_2(24, static_cast<std::uint32_t>(i));
            emit_check_error();
            break;

        case Opcode::branch: {
            const auto target = resolve_branch_target(ins.branch_target_value());
            if (!target) {
                entry.status = 5;
                return nullptr;
            }
            pending_branches.push_back({e.emit_branch_placeholder(kAl), *target});
            break;
        }

        case Opcode::branch_true:
        case Opcode::branch_false: {
            const auto target = resolve_branch_target(ins.branch_target_value());
            if (!target) {
                entry.status = 5;
                return nullptr;
            }
            const bool bt = (op == Opcode::branch_true);
            e.emit_ldr_off(0, 5, -8);
            e.emit_ldr_off(1, 5, -4);
            e.emit_imm32(6, kInt32Hi);
            e.emit_cmp_reg(1, 6);
            const std::size_t not_int = e.emit_branch_placeholder(kNe);
            e.emit_sub_imm(5, 5, 8);
            e.emit_cmp_imm8(0, 0);
            pending_branches.push_back({e.emit_branch_placeholder(bt ? kGt : kLe), *target});
            const std::size_t done_int = e.emit_branch_placeholder(kAl);

            e.patch_branch(not_int, e.pos());
            e.emit_imm32(6, kImmHi);
            e.emit_cmp_reg(1, 6);
            const std::size_t slow = e.emit_branch_placeholder(kNe);
            e.emit_sub_imm(5, 5, 8);
            e.emit_cmp_imm8(0, 2);
            pending_branches.push_back({e.emit_branch_placeholder(bt ? kEq : kNe), *target});
            const std::size_t done_imm = e.emit_branch_placeholder(kAl);

            e.patch_branch(slow, e.pos());
            e.emit_call_helper_slot_1(28);
            e.emit_cmp_imm8(0, 0);
            pending_branches.push_back({e.emit_branch_placeholder(bt ? kNe : kEq), *target});

            const std::size_t done = e.pos();
            e.patch_branch(done_int, done);
            e.patch_branch(done_imm, done);
            break;
        }

        case Opcode::ret:
            emit_ret_epilogue();
            break;

        case Opcode::exit:
            e.emit_mov_imm8(0, 0);
            e.emit_str_off(0, 4, 48);
            e.emit_str_off(9, 4, 52);
            e.emit_str_off(5, 4, 0);
            e.emit_mov_imm8(0, 1);
            e.emit(0xE8BD87F0U);
            break;

        default:
            entry.status = 9;
            return nullptr;
        }
        if (e.overflow) {
            entry.status = 7;
            return nullptr;
        }
    }

    // Fallthrough end of program -> return int32(0)
    instr_arm_pos[n] = e.pos();
    e.emit_mov_imm8(0, 0);
    e.emit_str_off(0, 4, 48);
    e.emit_str_off(9, 4, 52);
    e.emit_str_off(5, 4, 0);
    e.emit_mov_imm8(0, 1);
    e.emit(0xE8BD87F0U);

    // Error epilogue (returns 0)
    const std::size_t err_epilogue = e.pos();
    e.emit_str_off(5, 4, 0);
    e.emit_mov_imm8(0, 0);
    e.emit(0xE8BD87F0U);

    if (e.overflow) {
        entry.status = 7;
        return nullptr;
    }

    for (const auto &pb : pending_branches)
        e.patch_branch(pb.arm_idx, instr_arm_pos[pb.target_instr]);
    for (const auto eb : epilogue_branches)
        e.patch_branch(eb, err_epilogue);

    const std::size_t aligned_words = (e.count + 7U) & ~std::size_t{7U};
    if (s_jit_cursor + aligned_words > kJitCodeWords) {
        entry.status = 4;
        return nullptr;
    }

    DC_FlushRange(e.base, e.count * sizeof(std::uint32_t));
    IC_InvalidateRange(e.base, e.count * sizeof(std::uint32_t));

    s_jit_cursor += aligned_words;
    entry.fn = reinterpret_cast<DsiJitFn>(e.base);
    entry.status = 1;
    return entry.fn;
}

std::size_t dsi_jit_used_bytes() noexcept {
    return s_jit_cursor * sizeof(std::uint32_t);
}

bool dsi_jit_is_compiled(int code) noexcept {
    for (const auto &slot : s_compiled_cache) {
        if (slot.attempted && slot.code == code)
            return slot.fn != nullptr;
    }
    return false;
}

int dsi_jit_status(int code) noexcept {
    for (const auto &slot : s_compiled_cache) {
        if (slot.code == code)
            return slot.status;
    }
    return 0;
}

void ensure_var_read_thunk() noexcept {
    if (s_var_read_thunk)
        return;
    ArmEmitter e{s_jit_buf + s_jit_cursor, kJitCodeWords - s_jit_cursor, 0, false};
    s_var_read_thunk = e.base;
    e.emit(0xE20030FFU); // AND r3, r0, #255
    e.emit(0xE0833103U); // ADD r3, r3, r3, LSL #2
    e.emit_ldr_off(6, 4, 68);
    e.emit(0xE0863103U); // ADD r3, r6, r3, LSL #2
    e.emit_ldr_off(6, 3, 8);
    e.emit_cmp_reg(6, 0);
    const std::size_t slow1 = e.emit_branch_placeholder(kNe);
    e.emit_ldr_off(6, 3, 4);
    e.emit_cmp_imm8(6, 0);
    const std::size_t slow2 = e.emit_branch_placeholder(kEq);

    e.emit(0xE3710007U); // CMN r1, #7
    const std::size_t not_local = e.emit_branch_placeholder(kNe);
    e.emit_ldr_off(7, 3, 12);
    e.emit_ldr_off(8, 4, 40);
    e.emit_cmp_reg(7, 8);
    const std::size_t slow3 = e.emit_branch_placeholder(kNe);
    e.emit_ldr_off(7, 3, 0);
    e.emit_ldr_off(8, 4, 72);
    e.emit_cmp_reg(7, 8);
    const std::size_t slow4 = e.emit_branch_placeholder(kNe);
    const std::size_t hit_local = e.emit_branch_placeholder(kAl);

    e.patch_branch(not_local, e.pos());
    e.emit_ldr_off(7, 3, 12);
    e.emit_ldr_off(8, 4, 84);
    e.emit_cmp_reg(7, 8);
    const std::size_t slow5 = e.emit_branch_placeholder(kNe);
    e.emit_ldr_off(7, 3, 0);
    e.emit(0xE3710005U); // CMN r1, #5
    const std::size_t not_global = e.emit_branch_placeholder(kNe);
    e.emit_ldr_off(8, 4, 76);
    e.emit_cmp_reg(7, 8);
    const std::size_t slow6 = e.emit_branch_placeholder(kNe);
    const std::size_t hit_global = e.emit_branch_placeholder(kAl);

    e.patch_branch(not_global, e.pos());
    e.emit(0xE3710001U); // CMN r1, #1
    e.emit(0x13710006U); // CMNNE r1, #6
    const std::size_t slow7 = e.emit_branch_placeholder(kNe);
    e.emit_ldr_off(8, 4, 80);
    e.emit_cmp_imm8(8, 0);
    const std::size_t slow8 = e.emit_branch_placeholder(kEq);
    e.emit_cmp_reg(7, 8);
    const std::size_t slow9 = e.emit_branch_placeholder(kNe);
    e.emit_ldr_off(7, 3, 16);
    e.emit_ldr_off(8, 4, 88);
    e.emit_cmp_reg(7, 8);
    const std::size_t slow10 = e.emit_branch_placeholder(kNe);

    const std::size_t hit = e.pos();
    e.patch_branch(hit_local, hit);
    e.patch_branch(hit_global, hit);
    e.emit_ldr_off(7, 6, 0);
    e.emit_ldr_off(8, 6, 4);
    e.emit_and_reg(0, 8, 10);
    e.emit_cmp_reg(0, 10);
    const std::size_t push_ok = e.emit_branch_placeholder(kNe);
    e.emit_tst_imm_rot(8, 7, 8); // TST r8, #0x00070000 (any non-Imm boxed tag)
    const std::size_t slow11 = e.emit_branch_placeholder(kNe);

    e.patch_branch(push_ok, e.pos());
    e.emit_ldr_off(0, 4, 8);
    e.emit_cmp_reg(5, 0);
    const std::size_t slow12 = e.pos();
    e.emit(0x2A000000U); // BHS slow
    e.emit_str_post(7, 5, 4);
    e.emit_str_post(8, 5, 4);
    e.emit_mov_imm8(0, 0);
    e.emit(0xE12FFF1EU); // BX lr

    const std::size_t slow = e.pos();
    for (const auto idx : {slow1, slow2, slow3, slow4, slow5, slow6, slow7, slow8, slow9, slow10, slow11, slow12})
        e.patch_branch(idx, slow);
    e.emit(0xE52DE008U); // STR lr, [sp, #-8]!
    e.emit_str_off(5, 4, 0);
    e.emit_mov_reg(0, 4);
    e.emit_mov_reg(1, 2);
    e.emit_ldr_off(12, 4, 64);
    e.emit_ldr_off(12, 12, 0);
    e.emit_blx_reg(12);
    e.emit_ldr_off(5, 4, 0);
    e.emit_ldr_off(0, 4, 56);
    e.emit(0xE49DF008U); // LDR pc, [sp], #8

    const std::size_t aligned = (e.count + 7U) & ~std::size_t{7U};
    DC_FlushRange(e.base, e.count * sizeof(std::uint32_t));
    IC_InvalidateRange(e.base, e.count * sizeof(std::uint32_t));
    s_jit_cursor += aligned;
}

} // namespace regml
#endif
