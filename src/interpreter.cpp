#include "interpreter.hpp"
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
namespace regml {
namespace {
DataType runtime_type(const Value &value) noexcept {
    switch (value.index()) {
    case 0:
        return DataType::int32;
    case 1:
        return DataType::real;
    case 2:
        return DataType::boolean;
    case 3:
    case 4:
        return DataType::string;
    default:
        return DataType::variable;
    }
}
bool compare(double left, double right, std::uint8_t kind, std::size_t offset) {
    if (kind < 1 || kind > 6)
        throw Error(ErrorKind::malformed, "unknown comparison kind", offset);
    return compare_numbers(left, right, kind);
}
} // namespace
bool compare_numbers(double left, double right, std::uint8_t kind, double epsilon) {
    const bool equal = left == right || std::fabs(left - right) <= epsilon;
    switch (kind) {
    case 1:
        return !equal && left < right;
    case 2:
        return equal || left < right;
    case 3:
        return equal;
    case 4:
        return !equal;
    case 5:
        return equal || left > right;
    case 6:
        return !equal && left > right;
    default:
        throw Error(ErrorKind::malformed, "unknown comparison kind");
    }
}
VmResult execute_numeric(const Program &program, VmOptions options) {
    ExecutionContext context;
    return execute(program, context, std::move(options));
}
namespace {
struct PooledValueVector {
    std::vector<Value> vec;
    explicit PooledValueVector(std::size_t min_capacity = 0) {
        auto &pool = pool_storage();
        if (!pool.empty()) {
            vec = std::move(pool.back());
            pool.pop_back();
        }
        if (vec.capacity() < min_capacity)
            vec.reserve(min_capacity);
    }
    ~PooledValueVector() {
        vec.clear();
        auto &pool = pool_storage();
        if (pool.size() < 64)
            pool.push_back(std::move(vec));
    }
    PooledValueVector(const PooledValueVector &) = delete;
    PooledValueVector &operator=(const PooledValueVector &) = delete;

private:
    static std::vector<std::vector<Value>> &pool_storage() {
        thread_local std::vector<std::vector<Value>> pool;
        return pool;
    }
};
struct ProgramBindingsCache {
    const VmBindings *bindings = nullptr;
    std::size_t var_count = 0;
    std::size_t func_count = 0;
    std::size_t str_count = 0;
    std::size_t local_var_ops = 0;
    std::vector<const VariableBinding *> vars;
    std::vector<const std::string *> funcs;
    std::vector<const std::string *> strs;
    std::vector<std::uint32_t> branch_targets;
};
const ProgramBindingsCache *resolve_program_bindings(const Program &program,
                                                     const VmBindings *bindings) {
    if (!bindings)
        return nullptr;
    thread_local std::unordered_map<const Program *, ProgramBindingsCache> cache;
    auto &entry = cache[&program];
    if (entry.bindings == bindings && entry.vars.size() == program.instructions.size() &&
        entry.var_count == bindings->variables.size() && entry.func_count == bindings->functions.size() &&
        entry.str_count == bindings->strings.size()) {
        return &entry;
    }
    entry.bindings = bindings;
    entry.var_count = bindings->variables.size();
    entry.func_count = bindings->functions.size();
    entry.str_count = bindings->strings.size();
    entry.local_var_ops = 0;
    const std::size_t n = program.instructions.size();
    entry.vars.assign(n, nullptr);
    entry.funcs.assign(n, nullptr);
    entry.strs.assign(n, nullptr);
    entry.branch_targets.assign(n, std::numeric_limits<std::uint32_t>::max());
    for (std::size_t i = 0; i < n; ++i) {
        const auto &ins = program.instructions[i];
        if (const auto vit = bindings->variables.find(ins.offset); vit != bindings->variables.end()) {
            entry.vars[i] = &vit->second;
            if (vit->second.scope == VariableScope::local)
                ++entry.local_var_ops;
        }
        if (const auto fit = bindings->functions.find(ins.offset); fit != bindings->functions.end())
            entry.funcs[i] = &fit->second;
        if (ins.type1 == DataType::string && ins.has_reference()) {
            if (const auto sit = bindings->strings.find(ins.reference_value()); sit != bindings->strings.end())
                entry.strs[i] = &sit->second;
        }
        if ((ins.opcode() == Opcode::branch || ins.opcode() == Opcode::branch_true ||
             ins.opcode() == Opcode::branch_false) &&
            ins.has_branch_target()) {
            if (const auto target = program.instruction_at(ins.branch_target_value());
                target && *target < n) {
                entry.branch_targets[i] = static_cast<std::uint32_t>(*target);
            }
        }
    }
    return &entry;
}
struct PooledPtrVector {
    std::vector<Value *> vec;
    explicit PooledPtrVector(std::size_t count) {
        auto &pool = pool_storage();
        if (!pool.empty()) {
            vec = std::move(pool.back());
            pool.pop_back();
        }
        vec.assign(count, nullptr);
    }
    ~PooledPtrVector() {
        vec.clear();
        auto &pool = pool_storage();
        if (pool.size() < 32)
            pool.push_back(std::move(vec));
    }
    PooledPtrVector(const PooledPtrVector &) = delete;
    PooledPtrVector &operator=(const PooledPtrVector &) = delete;

private:
    static std::vector<std::vector<Value *>> &pool_storage() {
        thread_local std::vector<std::vector<Value *>> pool;
        return pool;
    }
};
} // namespace

VmResult execute(const Program &program, ExecutionContext &context, VmOptions options) {
    if (program.bytecode_version != 15 && program.bytecode_version != 16 && program.bytecode_version != 17)
        throw Error(ErrorKind::unsupported, "numeric VM requires bytecode 15, 16, or 17", program.origin);
    VmResult result;
    PooledValueVector stack_guard(std::min(options.max_stack_values, std::size_t{64}));
    auto &stack = stack_guard.vec;
    const ProgramBindingsCache *pb_cache = resolve_program_bindings(program, context.bindings);
    if (context.locals.empty() && pb_cache && pb_cache->local_var_ops > 0)
        context.locals.reserve(std::min<std::size_t>(pb_cache->local_var_ops, 64));
    PooledPtrVector val_ptrs_guard(program.instructions.size());
    auto &val_ptrs = val_ptrs_guard.vec;
    VariableStore *cached_self = context.self;
    std::size_t cached_self_size = cached_self ? cached_self->size() : 0;
    std::size_t cached_global_size = context.globals ? context.globals->size() : 0;
    std::size_t pc = 0;
    std::size_t instruction_index = 0;
    if (pc != program.byte_length) {
        const auto entry = program.instruction_at(pc);
        if (!entry || *entry >= program.instructions.size())
            throw Error(ErrorKind::vm, "program counter is not an instruction boundary", program.origin + pc);
        instruction_index = *entry;
    }
    while (pc != program.byte_length) {
        const auto &ins = program.instructions[instruction_index];
        const auto absolute = program.origin + pc;
        if (result.instructions_executed >= options.instruction_budget)
            throw Error(ErrorKind::vm, "instruction budget exhausted", absolute);
        ++result.instructions_executed;
        if (options.trace)
            options.trace(ins, stack);
        auto push = [&](auto &&value) {
            if (stack.size() >= options.max_stack_values)
                throw Error(ErrorKind::vm, "operand stack limit exceeded", absolute);
            stack.emplace_back(std::forward<decltype(value)>(value));
            if (stack.size() > result.peak_stack_values)
                result.peak_stack_values = stack.size();
        };
        auto pop = [&]() -> Value {
            if (stack.empty())
                throw Error(ErrorKind::vm, "operand stack underflow", absolute);
            auto value = std::move(stack.back());
            stack.pop_back();
            return value;
        };
        auto check_type = [&](const Value &value, DataType type) {
            if (type == DataType::variable)
                return;
            const auto actual = runtime_type(value);
            if (actual != type && !(type == DataType::float32 && actual == DataType::real))
                throw Error(ErrorKind::unsupported, "numeric VM requires explicit matching scalar types",
                            absolute);
        };
        auto narrow = [&](std::int64_t value) -> std::int32_t {
            if (value < std::numeric_limits<std::int32_t>::min() ||
                value > std::numeric_limits<std::int32_t>::max())
                throw Error(ErrorKind::unsupported, "integer overflow semantics are not implemented",
                            absolute);
            return static_cast<std::int32_t>(value);
        };
        auto truth = [&](const Value &value) -> bool {
            return value_truthy(value);
        };
        auto variable_store = [&](const VariableBinding &binding) -> VariableStore & {
            switch (binding.scope) {
            case VariableScope::local:
                return context.locals;
            case VariableScope::self:
                if (context.self)
                    return *context.self;
                break;
            case VariableScope::global:
                if (context.globals)
                    return *context.globals;
                break;
            }
            throw Error(ErrorKind::vm, "variable scope is unavailable", absolute);
        };
        auto variable_binding = [&]() -> const VariableBinding & {
            if (pb_cache) {
                if (const auto *b = pb_cache->vars[instruction_index])
                    return *b;
            } else if (context.bindings) {
                const auto it = context.bindings->variables.find(ins.offset);
                if (it != context.bindings->variables.end())
                    return it->second;
            }
            throw Error(ErrorKind::unsupported, "variable instruction has no resolved binding", absolute);
        };
        auto try_cached_var = [&](const VariableBinding &binding) -> Value * {
            if (binding.scope == VariableScope::local) {
                return val_ptrs[instruction_index];
            }
            if (binding.scope == VariableScope::self) {
                if (context.self != cached_self || !context.self || context.self->size() < cached_self_size)
                    return nullptr;
                return val_ptrs[instruction_index];
            }
            if (!context.globals || context.globals->size() < cached_global_size)
                return nullptr;
            return val_ptrs[instruction_index];
        };
        auto store_cached_var = [&](const VariableBinding &binding, Value *ptr) noexcept {
            if (binding.scope == VariableScope::local) {
                val_ptrs[instruction_index] = ptr;
            } else if (binding.scope == VariableScope::self) {
                if (context.self == cached_self && context.self) {
                    cached_self_size = context.self->size();
                    val_ptrs[instruction_index] = ptr;
                }
            } else if (context.globals) {
                cached_global_size = context.globals->size();
                val_ptrs[instruction_index] = ptr;
            }
        };
        std::size_t next = pc + ins.size;
        switch (ins.opcode()) {
        case Opcode::push_i:
        case Opcode::push:
        case Opcode::push_local:
        case Opcode::push_global:
        case Opcode::push_builtin:
            if (ins.type1 == DataType::variable) {
                const auto &binding = variable_binding();
                if (Value *cached = try_cached_var(binding)) {
                    push(*cached);
                    break;
                }
                auto &store = variable_store(binding);
                const auto found_value = store.find(binding.name);
                if (found_value == store.end())
                    throw Error(ErrorKind::vm, "variable is not initialized: " + binding.name, absolute);
                store_cached_var(binding, &found_value->second);
                push(found_value->second);
            } else if (ins.type1 == DataType::string && ins.has_reference() && context.bindings) {
                const std::string *str_ptr = pb_cache ? pb_cache->strs[instruction_index] : nullptr;
                if (!str_ptr) {
                    const auto string = context.bindings->strings.find(ins.reference_value());
                    if (string == context.bindings->strings.end())
                        throw Error(ErrorKind::vm, "string constant is not resolved", absolute);
                    str_ptr = &string->second;
                }
                push(*str_ptr);
            } else if (ins.immediate_kind == Instruction::ImmediateKind::int32)
                push(ins.immediate_i32());
            else if (ins.immediate_kind == Instruction::ImmediateKind::real64)
                push(ins.immediate_real());
            else if (ins.immediate_kind == Instruction::ImmediateKind::real32)
                push(ins.immediate_real());
            else
                throw Error(ErrorKind::unsupported, "only int32/double constants are executable", absolute);
            break;
        case Opcode::pop: {
            if (ins.type1 == DataType::int16)
                throw Error(ErrorKind::unsupported, "stack swap pop variant is not implemented", absolute);
            const auto &binding = variable_binding();
            auto value = pop();
            check_type(value, ins.type1);
            if (Value *cached = try_cached_var(binding)) {
                *cached = std::move(value);
                break;
            }
            const auto [it, _] = variable_store(binding).insert_or_assign(binding.name, std::move(value));
            store_cached_var(binding, &it->second);
            break;
        }
        case Opcode::call: {
            if (!context.bindings || !context.call_builtin)
                throw Error(ErrorKind::unsupported, "call has no built-in host", absolute);
            const std::string *func_name = pb_cache ? pb_cache->funcs[instruction_index] : nullptr;
            if (!func_name) {
                const auto function = context.bindings->functions.find(ins.offset);
                if (function == context.bindings->functions.end())
                    throw Error(ErrorKind::unsupported, "call has no resolved function binding", absolute);
                func_name = &function->second;
            }
            const auto count = static_cast<std::size_t>(ins.word & 0xffff);
            if (count > stack.size())
                throw Error(ErrorKind::vm, "not enough call arguments on the stack", absolute);
            if (count == 0) {
                try {
                    push(context.call_builtin(*func_name, {}));
                } catch (const Error &error) {
                    if (error.offset())
                        throw;
                    throw Error(error.kind(), std::string(error.what()) + " in " + *func_name, absolute);
                }
                break;
            }
            PooledValueVector arguments_guard(count);
            auto &arguments = arguments_guard.vec;
            // argument zero sits at the top of the stack
            for (std::size_t i = 0; i < count; ++i) {
                arguments.push_back(std::move(stack.back()));
                stack.pop_back();
            }
            try {
                push(context.call_builtin(*func_name, arguments));
            } catch (const Error &error) {
                if (error.offset())
                    throw;
                throw Error(error.kind(), std::string(error.what()) + " in " + *func_name, absolute);
            }
            break;
        }
        case Opcode::conv: {
            if (stack.empty())
                throw Error(ErrorKind::vm, "operand stack underflow", absolute);
            Value &top = stack.back();
            check_type(top, ins.type1);
            const auto t2 = ins.type2();
            if (ins.type1 == t2 || t2 == DataType::variable)
                break;
            if (ins.type1 == DataType::variable && (t2 == DataType::real || t2 == DataType::float32))
                top = value_number(top);
            else if ((t2 == DataType::real || t2 == DataType::float32) &&
                     value_holds<std::int32_t>(top))
                top = static_cast<double>(value_get<std::int32_t>(top));
            else if (t2 == DataType::boolean && value_holds<std::int32_t>(top))
                top = (value_get<std::int32_t>(top) != 0);
            else if (ins.type1 == DataType::variable && t2 == DataType::boolean &&
                     value_holds<std::monostate>(top))
                top = false;
            else
                throw Error(ErrorKind::unsupported, "conversion is not implemented by the numeric VM",
                            absolute);
            break;
        }
        case Opcode::add:
        case Opcode::sub:
        case Opcode::mul:
        case Opcode::div:
        case Opcode::cmp: {
            const auto right = pop();
            const auto left = pop();
            if (ins.opcode() == Opcode::add && value_is_string(left) && value_is_string(right)) {
                check_type(right, ins.type1);
                check_type(left, ins.type2());
                const auto a = value_string_view(left);
                const auto b = value_string_view(right);
                if (a.size() > 1'048'576 || b.size() > 1'048'576 - a.size())
                    throw Error(ErrorKind::vm, "string result exceeds scalar VM limit", absolute);
                std::string result;
                result.reserve(a.size() + b.size());
                result.append(a).append(b);
                push(std::move(result));
                break;
            }
            if (ins.type1 == DataType::variable || ins.type2() == DataType::variable) {
                check_type(right, ins.type1);
                check_type(left, ins.type2());
                if (ins.opcode() == Opcode::cmp && (value_holds<std::monostate>(left) ||
                                                    value_holds<std::monostate>(right))) {
                    const bool equal = value_holds<std::monostate>(left) &&
                                       value_holds<std::monostate>(right);
                    if (ins.comparison() == 3)
                        push(equal);
                    else if (ins.comparison() == 4)
                        push(!equal);
                    else
                        push(false);
                    break;
                }
                if (ins.opcode() == Opcode::cmp && (value_is_string(left) || value_is_string(right))) {
                    if (value_is_string(left) && value_is_string(right)) {
                        const auto a = value_string_view(left);
                        const auto b = value_string_view(right);
                        bool res = false;
                        switch (ins.comparison()) {
                        case 1: res = a < b; break;
                        case 2: res = a <= b; break;
                        case 3: res = a == b; break;
                        case 4: res = a != b; break;
                        case 5: res = a >= b; break;
                        case 6: res = a > b; break;
                        default: throw Error(ErrorKind::malformed, "unknown comparison kind", absolute);
                        }
                        push(res);
                        break;
                    }
                    auto try_parse_real = [](std::string_view sv, double &out) noexcept -> bool {
                        while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n'))
                            sv.remove_prefix(1);
                        while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n'))
                            sv.remove_suffix(1);
                        if (sv.empty())
                            return false;
                        std::string s(sv);
                        char *end = nullptr;
                        out = std::strtod(s.c_str(), &end);
                        return end == s.c_str() + s.size() && std::isfinite(out);
                    };
                    double a = 0.0, b = 0.0;
                    bool ok = true;
                    if (value_is_string(left))
                        ok = try_parse_real(value_string_view(left), a);
                    else
                        a = value_number(left);
                    if (ok) {
                        if (value_is_string(right))
                            ok = try_parse_real(value_string_view(right), b);
                        else
                            b = value_number(right);
                    }
                    if (!ok) {
                        if (ins.comparison() == 3)
                            push(false);
                        else if (ins.comparison() == 4)
                            push(true);
                        else
                            push(false);
                    } else {
                        push(compare(a, b, ins.comparison(), absolute));
                    }
                    break;
                }
                if (value_holds<std::int32_t>(left) &&
                    value_holds<std::int32_t>(right)) {
                    const auto a = value_get<std::int32_t>(left);
                    const auto b = value_get<std::int32_t>(right);
                    if (ins.opcode() == Opcode::cmp) {
                        bool res = false;
                        switch (ins.comparison()) {
                        case 1: res = a < b; break;
                        case 2: res = a <= b; break;
                        case 3: res = a == b; break;
                        case 4: res = a != b; break;
                        case 5: res = a >= b; break;
                        case 6: res = a > b; break;
                        default: throw Error(ErrorKind::malformed, "unknown comparison kind", absolute);
                        }
                        push(res);
                        break;
                    }
                    if (ins.opcode() == Opcode::add || ins.opcode() == Opcode::sub ||
                        ins.opcode() == Opcode::mul) {
                        const std::int64_t r64 =
                            ins.opcode() == Opcode::add
                                ? static_cast<std::int64_t>(a) + static_cast<std::int64_t>(b)
                                : ins.opcode() == Opcode::sub
                                      ? static_cast<std::int64_t>(a) - static_cast<std::int64_t>(b)
                                      : static_cast<std::int64_t>(a) * static_cast<std::int64_t>(b);
                        if (r64 >= std::numeric_limits<std::int32_t>::min() &&
                            r64 <= std::numeric_limits<std::int32_t>::max())
                            push(static_cast<std::int32_t>(r64));
                        else
                            push(static_cast<double>(r64));
                        break;
                    }
                }
                const auto a = value_number(left);
                const auto b = value_number(right);
                if (ins.opcode() == Opcode::cmp)
                    push(compare(a, b, ins.comparison(), absolute));
                else if (ins.opcode() == Opcode::add)
                    push(a + b);
                else if (ins.opcode() == Opcode::sub)
                    push(a - b);
                else if (ins.opcode() == Opcode::mul)
                    push(a * b);
                else {
                    if (b == 0)
                        throw Error(ErrorKind::unsupported,
                                    "division-by-zero compatibility is not implemented", absolute);
                    push(a / b);
                }
                break;
            }
            if (ins.type1 != ins.type2())
                throw Error(ErrorKind::unsupported, "mixed arithmetic operand types are not implemented",
                            absolute);
            check_type(right, ins.type1);
            check_type(left, ins.type2());
            if (ins.type1 == DataType::int32) {
                const auto a = static_cast<std::int64_t>(value_get<std::int32_t>(left));
                const auto b = static_cast<std::int64_t>(value_get<std::int32_t>(right));
                if (ins.opcode() == Opcode::cmp) {
                    bool res = false;
                    switch (ins.comparison()) {
                    case 1: res = a < b; break;
                    case 2: res = a <= b; break;
                    case 3: res = a == b; break;
                    case 4: res = a != b; break;
                    case 5: res = a >= b; break;
                    case 6: res = a > b; break;
                    default: throw Error(ErrorKind::malformed, "unknown comparison kind", absolute);
                    }
                    push(res);
                } else if (ins.opcode() == Opcode::add)
                    push(narrow(a + b));
                else if (ins.opcode() == Opcode::sub)
                    push(narrow(a - b));
                else if (ins.opcode() == Opcode::mul)
                    push(narrow(a * b));
                else
                    throw Error(ErrorKind::unsupported,
                                "integer-typed div result semantics are not implemented", absolute);
            } else if (ins.type1 == DataType::real || ins.type1 == DataType::float32) {
                const auto a = value_get<double>(left);
                const auto b = value_get<double>(right);
                auto push_real = [&](double value) {
                    push(ins.type1 == DataType::float32 ? static_cast<double>(static_cast<float>(value))
                                                        : value);
                };
                if (ins.opcode() == Opcode::cmp)
                    push(compare(a, b, ins.comparison(), absolute));
                else if (ins.opcode() == Opcode::add)
                    push_real(a + b);
                else if (ins.opcode() == Opcode::sub)
                    push_real(a - b);
                else if (ins.opcode() == Opcode::mul)
                    push_real(a * b);
                else {
                    if (b == 0)
                        throw Error(ErrorKind::unsupported,
                                    "division-by-zero compatibility is not implemented", absolute);
                    push_real(a / b);
                }
            } else
                throw Error(ErrorKind::unsupported, "arithmetic value type is not implemented", absolute);
            break;
        }
        case Opcode::bit_or:
        case Opcode::bit_and:
        case Opcode::bit_xor: {
            const auto right = pop();
            const auto left = pop();
            if (ins.type1 != DataType::boolean || ins.type2() != DataType::boolean)
                throw Error(ErrorKind::unsupported, "integer bit operations are not implemented", absolute);
            check_type(right, ins.type1);
            check_type(left, ins.type2());
            const bool a = value_get<bool>(left), b = value_get<bool>(right);
            if (ins.opcode() == Opcode::bit_or)
                push(a || b);
            else if (ins.opcode() == Opcode::bit_and)
                push(a && b);
            else
                push(a != b);
            break;
        }
        case Opcode::neg: {
            if (stack.empty())
                throw Error(ErrorKind::vm, "operand stack underflow", absolute);
            Value &top = stack.back();
            check_type(top, ins.type1);
            if (top.is_int32())
                top = narrow(-static_cast<std::int64_t>(top.as_int32()));
            else if (top.is_double())
                top = -top.as_double();
            else
                throw Error(ErrorKind::unsupported, "negation requires a number", absolute);
            break;
        }
        case Opcode::dup:
            if (ins.extra() != 0 || ((ins.word >> 8) & 0xff) != 0)
                throw Error(ErrorKind::unsupported, "only the basic dup variant is implemented", absolute);
            if (stack.empty())
                throw Error(ErrorKind::vm, "operand stack underflow", absolute);
            check_type(stack.back(), ins.type1);
            push(Value(stack.back()));
            break;
        case Opcode::popz: {
            if (stack.empty())
                throw Error(ErrorKind::vm, "operand stack underflow", absolute);
            check_type(stack.back(), ins.type1);
            stack.pop_back();
            break;
        }
        case Opcode::branch:
        case Opcode::branch_true:
        case Opcode::branch_false: {
            bool take = true;
            if (ins.opcode() != Opcode::branch) {
                if (stack.empty())
                    throw Error(ErrorKind::vm, "operand stack underflow", absolute);
                take = truth(stack.back());
                stack.pop_back();
                if (ins.opcode() == Opcode::branch_false)
                    take = !take;
            }
            if (take) {
                if (!ins.has_branch_target())
                    throw Error(ErrorKind::vm, "branch has no decoded target", absolute);
                next = ins.branch_target_value();
                if (pb_cache) {
                    const auto target_idx = pb_cache->branch_targets[instruction_index];
                    if (target_idx != std::numeric_limits<std::uint32_t>::max()) {
                        instruction_index = target_idx;
                        pc = next;
                        continue;
                    }
                }
            }
            break;
        }
        case Opcode::ret: {
            auto value = pop();
            check_type(value, ins.type1);
            result.returned = std::move(value);
            return result;
        }
        case Opcode::exit:
            return result;
        default:
            throw Error(ErrorKind::unsupported,
                        std::string(opcode_name(ins.opcode())) +
                            " is decoded but not executable by the numeric VM",
                        absolute);
        }
        if (next == pc + ins.size) {
            if (next != program.byte_length) {
                ++instruction_index;
                if (instruction_index >= program.instructions.size() ||
                    program.instructions[instruction_index].offset != next)
                    throw Error(ErrorKind::vm, "program counter is not an instruction boundary",
                                program.origin + next);
            }
        } else if (next != program.byte_length) {
            const auto target = program.instruction_at(next);
            if (!target || *target >= program.instructions.size())
                throw Error(ErrorKind::vm, "program counter is not an instruction boundary",
                            program.origin + next);
            instruction_index = *target;
        }
        pc = next;
    }
    return result;
}
std::string value_text(const Value &value) {
    if (const auto number = value_get_if<std::int32_t>(&value))
        return std::to_string(*number);
    if (const auto boolean = value_get_if<bool>(&value))
        return *boolean ? "true" : "false";
    if (value_is_string(value))
        return std::string(value_string_view(value));
    if (value_holds<std::monostate>(value))
        return "undefined";
    if (value_holds<ArrayPtr>(value))
        return "[array]";
    if (value_holds<StructPtr>(value))
        return "[struct]";
    if (value_holds<FunctionReference>(value) || value_holds<CallablePtr>(value))
        return "[function]";
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::setprecision(std::numeric_limits<double>::max_digits10) << value_get<double>(value);
    return out.str();
}
double value_number(const Value &value) {
    if (const auto integer = value_get_if<std::int32_t>(&value))
        return *integer;
    if (const auto real = value_get_if<double>(&value))
        return *real;
    if (const auto boolean = value_get_if<bool>(&value))
        return *boolean ? 1 : 0;
    const char *type = "value";
    if (value_is_string(value))
        type = "string";
    else if (value_holds<std::monostate>(value))
        type = "undefined";
    else if (value_holds<ArrayPtr>(value))
        type = "array";
    else if (value_holds<FunctionReference>(value) || value_holds<CallablePtr>(value))
        type = "function";
    else if (value_holds<StructPtr>(value))
        type = "struct";
    throw Error(ErrorKind::vm, std::string("numeric argument requires a scalar number (got ") + type + ")");
}
bool value_truthy(const Value &value) {
    if (const auto integer = value_get_if<std::int32_t>(&value))
        // GameMaker treats numeric values <= 0.5 (including 0, unset alarms -1,
        // and noone -4) as false.
        return *integer > 0;
    if (const auto real = value_get_if<double>(&value))
        return *real > 0.5;
    if (const auto boolean = value_get_if<bool>(&value))
        return *boolean;
    if (const auto *string = value_get_if<std::string>(&value))
        return !string->empty();
    if (const auto string = value_get_if<PackageString>(&value))
        return !string->value.empty();
    if (value_holds<std::monostate>(value))
        return false;
    if (value_holds<FunctionReference>(value))
        return true;
    if (const auto callable = value_get_if<CallablePtr>(&value))
        return static_cast<bool>(*callable);
    if (const auto array = value_get_if<ArrayPtr>(&value))
        return static_cast<bool>(*array);
    if (const auto structure = value_get_if<StructPtr>(&value))
        return static_cast<bool>(*structure);
    return false;
}
std::vector<std::uint8_t> demo_bytecode() {
    constexpr std::uint32_t words[] = {0x840f0007, 0x840f0005, 0x0d220000,
                                       0x840f0015, 0x08220000, 0x9c020000};
    std::vector<std::uint8_t> bytes;
    for (auto word : words)
        for (unsigned shift = 0; shift < 32; shift += 8)
            bytes.push_back(static_cast<std::uint8_t>(word >> shift));
    return bytes;
}
} // namespace regml
