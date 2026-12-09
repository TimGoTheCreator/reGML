#include "interpreter.hpp"
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
namespace regml {
namespace {
DataType runtime_type(const Value &value) {
    if (std::holds_alternative<std::int32_t>(value))
        return DataType::int32;
    if (std::holds_alternative<double>(value))
        return DataType::real;
    if (std::holds_alternative<bool>(value))
        return DataType::boolean;
    if (value_is_string(value))
        return DataType::string;
    return DataType::variable;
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
} // namespace

VmResult execute(const Program &program, ExecutionContext &context, VmOptions options) {
    if (program.bytecode_version != 15 && program.bytecode_version != 16 && program.bytecode_version != 17)
        throw Error(ErrorKind::unsupported, "numeric VM requires bytecode 15, 16, or 17", program.origin);
    VmResult result;
    PooledValueVector stack_guard(std::min(options.max_stack_values, std::size_t{64}));
    auto &stack = stack_guard.vec;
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
        auto push = [&](Value value) {
            if (stack.size() >= options.max_stack_values)
                throw Error(ErrorKind::vm, "operand stack limit exceeded", absolute);
            stack.push_back(std::move(value));
            result.peak_stack_values = std::max(result.peak_stack_values, stack.size());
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
            if (context.bindings) {
                const auto it = context.bindings->variables.find(ins.offset);
                if (it != context.bindings->variables.end())
                    return it->second;
            }
            throw Error(ErrorKind::unsupported, "variable instruction has no resolved binding", absolute);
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
                auto &store = variable_store(binding);
                const auto found_value = store.find(binding.name);
                if (found_value == store.end())
                    throw Error(ErrorKind::vm, "variable is not initialized: " + binding.name, absolute);
                push(found_value->second);
            } else if (ins.type1 == DataType::string && ins.has_reference() && context.bindings) {
                const auto string = context.bindings->strings.find(ins.reference_value());
                if (string == context.bindings->strings.end())
                    throw Error(ErrorKind::vm, "string constant is not resolved", absolute);
                push(string->second);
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
            variable_store(binding).insert_or_assign(binding.name, std::move(value));
            break;
        }
        case Opcode::call: {
            if (!context.bindings || !context.call_builtin)
                throw Error(ErrorKind::unsupported, "call has no built-in host", absolute);
            const auto function = context.bindings->functions.find(ins.offset);
            if (function == context.bindings->functions.end())
                throw Error(ErrorKind::unsupported, "call has no resolved function binding", absolute);
            const auto count = static_cast<std::size_t>(ins.word & 0xffff);
            if (count > stack.size())
                throw Error(ErrorKind::vm, "not enough call arguments on the stack", absolute);
            PooledValueVector arguments_guard(count);
            auto &arguments = arguments_guard.vec;
            // argument zero sits at the top of the stack
            for (std::size_t i = 0; i < count; ++i) {
                arguments.push_back(std::move(stack.back()));
                stack.pop_back();
            }
            try {
                push(context.call_builtin(function->second, arguments));
            } catch (const Error &error) {
                if (error.offset())
                    throw;
                throw Error(error.kind(), std::string(error.what()) + " in " + function->second, absolute);
            }
            break;
        }
        case Opcode::conv: {
            auto value = pop();
            check_type(value, ins.type1);
            if (ins.type1 == ins.type2())
                push(std::move(value));
            else if (ins.type2() == DataType::variable)
                push(std::move(value));
            else if (ins.type1 == DataType::variable &&
                     (ins.type2() == DataType::real || ins.type2() == DataType::float32))
                push(value_number(value));
            else if ((ins.type2() == DataType::real || ins.type2() == DataType::float32) &&
                     std::holds_alternative<std::int32_t>(value))
                push(static_cast<double>(std::get<std::int32_t>(value)));
            else if (ins.type2() == DataType::boolean && std::holds_alternative<std::int32_t>(value))
                push(std::get<std::int32_t>(value) != 0);
            else if (ins.type1 == DataType::variable && ins.type2() == DataType::boolean &&
                     std::holds_alternative<std::monostate>(value))
                push(false);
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
                if (ins.opcode() == Opcode::cmp && (std::holds_alternative<std::monostate>(left) ||
                                                    std::holds_alternative<std::monostate>(right))) {
                    const bool equal = std::holds_alternative<std::monostate>(left) &&
                                       std::holds_alternative<std::monostate>(right);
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
                if (ins.opcode() == Opcode::cmp &&
                    std::holds_alternative<std::int32_t>(left) &&
                    std::holds_alternative<std::int32_t>(right)) {
                    const auto a = std::get<std::int32_t>(left);
                    const auto b = std::get<std::int32_t>(right);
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
                const auto a = static_cast<std::int64_t>(std::get<std::int32_t>(left));
                const auto b = static_cast<std::int64_t>(std::get<std::int32_t>(right));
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
                const auto a = std::get<double>(left);
                const auto b = std::get<double>(right);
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
            const bool a = std::get<bool>(left), b = std::get<bool>(right);
            if (ins.opcode() == Opcode::bit_or)
                push(a || b);
            else if (ins.opcode() == Opcode::bit_and)
                push(a && b);
            else
                push(a != b);
            break;
        }
        case Opcode::neg: {
            const auto value = pop();
            check_type(value, ins.type1);
            if (const auto *integer = std::get_if<std::int32_t>(&value))
                push(narrow(-static_cast<std::int64_t>(*integer)));
            else if (const auto *real = std::get_if<double>(&value))
                push(-*real);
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
            push(stack.back());
            break;
        case Opcode::popz: {
            const auto value = pop();
            check_type(value, ins.type1);
            break;
        }
        case Opcode::branch:
        case Opcode::branch_true:
        case Opcode::branch_false: {
            bool take = true;
            if (ins.opcode() != Opcode::branch) {
                take = truth(pop());
                if (ins.opcode() == Opcode::branch_false)
                    take = !take;
            }
            if (take) {
                if (!ins.has_branch_target())
                    throw Error(ErrorKind::vm, "branch has no decoded target", absolute);
                next = ins.branch_target_value();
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
    if (const auto *number = std::get_if<std::int32_t>(&value))
        return std::to_string(*number);
    if (const auto *boolean = std::get_if<bool>(&value))
        return *boolean ? "true" : "false";
    if (value_is_string(value))
        return std::string(value_string_view(value));
    if (std::holds_alternative<std::monostate>(value))
        return "undefined";
    if (std::holds_alternative<ArrayPtr>(value))
        return "[array]";
    if (std::holds_alternative<StructPtr>(value))
        return "[struct]";
    if (std::holds_alternative<FunctionReference>(value) || std::holds_alternative<CallablePtr>(value))
        return "[function]";
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::setprecision(std::numeric_limits<double>::max_digits10) << std::get<double>(value);
    return out.str();
}
double value_number(const Value &value) {
    if (const auto *integer = std::get_if<std::int32_t>(&value))
        return *integer;
    if (const auto *real = std::get_if<double>(&value))
        return *real;
    if (const auto *boolean = std::get_if<bool>(&value))
        return *boolean ? 1 : 0;
    const char *type = "value";
    if (value_is_string(value))
        type = "string";
    else if (std::holds_alternative<std::monostate>(value))
        type = "undefined";
    else if (std::holds_alternative<ArrayPtr>(value))
        type = "array";
    else if (std::holds_alternative<FunctionReference>(value) || std::holds_alternative<CallablePtr>(value))
        type = "function";
    else if (std::holds_alternative<StructPtr>(value))
        type = "struct";
    throw Error(ErrorKind::vm, std::string("numeric argument requires a scalar number (got ") + type + ")");
}
bool value_truthy(const Value &value) {
    if (const auto *integer = std::get_if<std::int32_t>(&value))
        // GameMaker treats numeric values <= 0.5 (including 0, unset alarms -1,
        // and noone -4) as false.
        return *integer > 0;
    if (const auto *real = std::get_if<double>(&value))
        return *real > 0.5;
    if (const auto *boolean = std::get_if<bool>(&value))
        return *boolean;
    if (const auto *string = std::get_if<std::string>(&value))
        return !string->empty();
    if (const auto *string = std::get_if<PackageString>(&value))
        return !string->value.empty();
    if (std::holds_alternative<std::monostate>(value))
        return false;
    if (std::holds_alternative<FunctionReference>(value))
        return true;
    if (const auto *callable = std::get_if<CallablePtr>(&value))
        return static_cast<bool>(*callable);
    if (const auto *array = std::get_if<ArrayPtr>(&value))
        return static_cast<bool>(*array);
    if (const auto *structure = std::get_if<StructPtr>(&value))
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
