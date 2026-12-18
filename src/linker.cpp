#include "linker.hpp"
#include <algorithm>
#include <array>
#include <iterator>
#include <limits>
#include <map>
#include <tuple>
namespace regml {
namespace {
bool variable_reference(const Instruction &ins) {
    return (ins.opcode() == Opcode::pop && ins.type1 != DataType::int16) ||
           ((ins.opcode() == Opcode::push || ins.opcode() == Opcode::push_local ||
             ins.opcode() == Opcode::push_global || ins.opcode() == Opcode::push_builtin) &&
            ins.type1 == DataType::variable);
}
bool optional_function_reference(const Instruction &ins, std::uint8_t version) {
    return version == 17 && ((ins.opcode() == Opcode::push && ins.type1 == DataType::int32) ||
                             (ins.opcode() == Opcode::extended && ins.type1 == DataType::int32));
}
bool function_reference(const Instruction &ins, std::uint8_t version) {
    return ins.opcode() == Opcode::call || optional_function_reference(ins, version);
}
} // namespace
LinkedPackage link_legacy_package(const Package &package,
                                  LoadLimits limits,
                                  bool retain_audit_maps,
                                  bool build_instruction_index,
                                  bool lazy_programs) {
    if (!package.general_info() || !package.general_info()->has_known_prefix)
        throw Error(ErrorKind::unsupported, "symbol linking requires known metadata");
    const auto version = package.general_info()->bytecode_version;
    if (version != 15 && version != 16 && version != 17)
        throw Error(ErrorKind::unsupported, "linking requires bytecode 15, 16, or 17");
    const auto &engine = package.general_info()->reported_version;
    if (version != 17 && engine[0] >= 2)
        throw Error(ErrorKind::unsupported, "legacy linker currently requires a GameMaker 1.x profile");
    LinkedPackage result;
    result.shared_code = version == 17;
    struct ProgramRange {
        std::size_t begin, end, index;
    };
    constexpr std::uint32_t reference_variable_flag = 0x40000000U;
    constexpr std::uint32_t reference_site_flag = 0x80000000U;
    constexpr std::uint32_t reference_operand_mask = 0x3fffffffU;
    static_assert(sizeof(LinkedPackage::ReferenceBinding) == 12);
    std::vector<LinkedPackage::ReferenceBinding> reference_bindings;
    const auto vari_count = [&](const Chunk &chunk) {
        if (chunk.size < 12)
            throw Error(ErrorKind::malformed, "invalid legacy VARI record range", chunk.data_offset);
        const auto records_size = chunk.size - 12;
        const auto padding_size = records_size % 20;
        if (padding_size != 0) {
            bool aligned_v17_padding = false;
            if (version == 17 && padding_size <= 15 && (chunk.data_offset % 16 + chunk.size % 16) % 16 == 0) {
                std::array<std::uint8_t, 15> tail{};
                package.read_into(chunk.data_offset + chunk.size - padding_size,
                                  std::span<std::uint8_t>(tail.data(), padding_size));
                aligned_v17_padding = std::all_of(tail.begin(), tail.begin() + static_cast<std::ptrdiff_t>(padding_size),
                                                  [](std::uint8_t byte) { return byte == 0; });
            }
            if (!aligned_v17_padding)
                throw Error(ErrorKind::malformed, "invalid legacy VARI record range", chunk.data_offset);
        }
        return records_size / 20;
    };
    const auto func_count = [&](const Chunk &chunk) {
        if (chunk.size < 4)
            throw Error(ErrorKind::malformed, "truncated function table", chunk.data_offset);
        std::array<std::uint8_t, 4> hdr{};
        package.read_into(chunk.data_offset, hdr);
        const auto count = static_cast<std::size_t>(BinaryView(hdr, chunk.data_offset).u32(0));
        if (count > limits.max_entries)
            throw Error(ErrorKind::unsupported, "function count exceeds limit", chunk.data_offset);
        if (count > (chunk.size - 4) / 12)
            throw Error(ErrorKind::malformed, "truncated function table", chunk.data_offset);
        return count;
    };
    std::vector<ProgramRange> ranges;
    std::vector<std::uint8_t> optional_bits;
    std::vector<std::uint32_t> site_values;
    if (lazy_programs) {
        std::size_t reference_count = 0;
        auto add_occurrences = [&](std::uint32_t occurrences, std::size_t at) {
            constexpr std::size_t max_instructions = 10'000'000;
            if (occurrences > max_instructions - reference_count)
                throw Error(ErrorKind::unsupported, "package reference limit exceeded", at);
            reference_count += occurrences;
        };
        if (const auto *chunk = package.find_chunk("VARI"); chunk && chunk->size) {
            const auto count = vari_count(*chunk);
            if (count > limits.max_entries)
                throw Error(ErrorKind::unsupported, "variable count exceeds limit", chunk->data_offset);
            std::array<std::uint8_t, 4080> buf{};
            constexpr std::size_t batch_records = buf.size() / 20;
            for (std::size_t base = 0; base < count; base += batch_records) {
                const auto batch = std::min(batch_records, count - base);
                const auto offset = chunk->data_offset + 12 + base * 20;
                package.read_into(offset, std::span<std::uint8_t>(buf.data(), batch * 20));
                const BinaryView data(std::span<const std::uint8_t>(buf.data(), batch * 20), offset);
                for (std::size_t i = 0; i < batch; ++i)
                    add_occurrences(data.u32(12 + i * 20), offset + 12 + i * 20);
            }
        }
        if (const auto *chunk = package.find_chunk("FUNC"); chunk && chunk->size) {
            const auto count = func_count(*chunk);
            std::array<std::uint8_t, 4080> buf{};
            constexpr std::size_t batch_records = buf.size() / 12;
            for (std::size_t base = 0; base < count; base += batch_records) {
                const auto batch = std::min(batch_records, count - base);
                const auto offset = chunk->data_offset + 4 + base * 12;
                package.read_into(offset, std::span<std::uint8_t>(buf.data(), batch * 12));
                const BinaryView data(std::span<const std::uint8_t>(buf.data(), batch * 12), offset);
                for (std::size_t i = 0; i < batch; ++i)
                    add_occurrences(data.u32(4 + i * 12), offset + 4 + i * 12);
            }
        }
        if (result.shared_code) {
            struct BlobKey {
                std::size_t offset, length, code_index;
            };
            std::vector<BlobKey> keys;
            keys.reserve(package.code().size());
            for (std::size_t i = 0; i < package.code().size(); ++i) {
                const auto &entry = package.code()[i];
                keys.push_back({entry.bytecode_offset, entry.bytecode_length, i});
            }
            std::sort(keys.begin(), keys.end(), [](const BlobKey &a, const BlobKey &b) {
                return std::tie(a.offset, a.length, a.code_index) < std::tie(b.offset, b.length, b.code_index);
            });
            result.code_to_program.resize(package.code().size());
            for (std::size_t k = 0; k < keys.size();) {
                const auto off = keys[k].offset;
                const auto len = keys[k].length;
                const auto program_index = result.programs.size();
                result.program_code_entries.push_back(keys[k].code_index);
                Program skeleton;
                skeleton.origin = off;
                skeleton.byte_length = len;
                skeleton.bytecode_version = version;
                result.programs.push_back(std::move(skeleton));
                if (len)
                    ranges.push_back({off, off + len, program_index});
                while (k < keys.size() && keys[k].offset == off && keys[k].length == len) {
                    result.code_to_program[keys[k].code_index] = program_index;
                    ++k;
                }
            }
        } else {
            ranges.reserve(package.code().size());
            result.programs.reserve(package.code().size());
            for (std::size_t i = 0; i < package.code().size(); ++i) {
                const auto &entry = package.code()[i];
                Program skeleton;
                skeleton.origin = entry.bytecode_offset;
                skeleton.byte_length = entry.bytecode_length;
                skeleton.bytecode_version = version;
                result.programs.push_back(std::move(skeleton));
                if (entry.bytecode_length)
                    ranges.push_back({entry.bytecode_offset, entry.bytecode_offset + entry.bytecode_length, i});
            }
        }
        std::sort(ranges.begin(), ranges.end(),
                  [](const auto &left, const auto &right) { return left.begin < right.begin; });
        for (std::size_t i = 1; i < ranges.size(); ++i)
            if (ranges[i].begin < ranges[i - 1].end)
                throw Error(ErrorKind::unsupported, "overlapping CODE blobs require a shared-code profile",
                            ranges[i].begin);
        result.program_reference_ranges.resize(result.programs.size());
        // don't let a bad occurrence count trigger a huge allocation before
        // we know those references are in the decoded instructions
        const auto reserve_hint =
            std::min({reference_count, package.code().size() * 64, std::size_t{512 * 1024}});
        result.reference_addresses.reserve(reserve_hint);
        site_values.reserve(reserve_hint);
        optional_bits.reserve((reserve_hint + 7) / 8);
        for (const auto &range : ranges) {
            const auto code_index = result.shared_code ? result.program_code_entries[range.index] : range.index;
            const auto bytes = package.code_bytes(code_index);
            auto program =
                decode(BinaryView(bytes, range.begin), version, {1'000'000, build_instruction_index});
            result.instruction_count += program.instructions.size();
            if (result.instruction_count > 10'000'000)
                throw Error(ErrorKind::unsupported, "package instruction limit exceeded");
            if (site_values.size() > std::numeric_limits<std::uint32_t>::max())
                throw Error(ErrorKind::unsupported, "compact reference table exceeds 32-bit range");
            auto &program_range = result.program_reference_ranges[range.index];
            program_range.offset = static_cast<std::uint32_t>(site_values.size());
            for (const auto &ins : program.instructions) {
                const bool variable_op = variable_reference(ins);
                const bool function_op = function_reference(ins, version);
                if (function_op || variable_op) {
                    const auto ref_idx = site_values.size();
                    result.reference_addresses.push_back(
                        static_cast<std::uint32_t>(program.origin + ins.offset));
                    site_values.push_back((ins.reference_value() & reference_operand_mask) |
                                          (variable_op ? reference_variable_flag : 0U) |
                                          reference_site_flag);
                    if ((ref_idx >> 3) >= optional_bits.size())
                        optional_bits.push_back(0);
                    if (optional_function_reference(ins, version))
                        optional_bits[ref_idx >> 3] |= static_cast<std::uint8_t>(1U << (ref_idx & 7));
                }
                if (ins.type1 == DataType::string && ins.has_reference() &&
                    ins.reference_value() >= package.strings().size())
                    throw Error(ErrorKind::malformed, "string immediate is out of range",
                                program.origin + ins.offset + 4);
            }
            const auto count = site_values.size() - program_range.offset;
            if (count > std::numeric_limits<std::uint32_t>::max())
                throw Error(ErrorKind::unsupported, "per-program reference table exceeds 32-bit range");
            program_range.count = static_cast<std::uint32_t>(count);
        }
    } else {
        ranges.reserve(package.code().size());
        result.programs.reserve(package.code().size());
        std::map<std::pair<std::size_t, std::size_t>, std::size_t> shared_blobs;
        if (result.shared_code)
            result.code_to_program.reserve(package.code().size());
        for (std::size_t i = 0; i < package.code().size(); ++i) {
            const auto &entry = package.code()[i];
            if (result.shared_code) {
                const auto key = std::pair{entry.bytecode_offset, entry.bytecode_length};
                if (const auto found = shared_blobs.find(key); found != shared_blobs.end()) {
                    result.code_to_program.push_back(found->second);
                    continue;
                }
                const auto shared_index = result.programs.size();
                shared_blobs.emplace(key, shared_index);
                result.code_to_program.push_back(shared_index);
                result.program_code_entries.push_back(i);
            }
            const auto bytes = package.code_bytes(i);
            auto program =
                decode(BinaryView(bytes, entry.bytecode_offset), version, {1'000'000, build_instruction_index});
            result.instruction_count += program.instructions.size();
            // check the total package size too; per-program limits aren't enough
            if (result.instruction_count > 10'000'000)
                throw Error(ErrorKind::unsupported, "package instruction limit exceeded");
            const auto program_index = result.shared_code ? result.code_to_program.back() : i;
            if (program.byte_length)
                ranges.push_back({program.origin, program.origin + program.byte_length, program_index});
            result.programs.push_back(std::move(program));
        }
        std::sort(ranges.begin(), ranges.end(),
                  [](const auto &left, const auto &right) { return left.begin < right.begin; });
        for (std::size_t i = 1; i < ranges.size(); ++i)
            if (ranges[i].begin < ranges[i - 1].end)
                throw Error(ErrorKind::unsupported, "overlapping CODE blobs require a shared-code profile",
                            ranges[i].begin);
    }
    auto find_instruction = [&](std::size_t address) -> Instruction * {
        const auto it = std::upper_bound(
            ranges.begin(), ranges.end(), address,
            [](std::size_t value, const ProgramRange &range) { return value < range.begin; });
        if (it == ranges.begin())
            return nullptr;
        const auto &range = *std::prev(it);
        if (address >= range.end)
            return nullptr;
        const auto index = result.programs[range.index].instruction_at(address - range.begin);
        return index ? &result.programs[range.index].instructions[*index] : nullptr;
    };
    auto read_symbol = [&](const BinaryView &data, std::size_t at, bool variable) {
        PackageSymbol symbol;
        symbol.name = package.string_pointer(data.u32(at));
        if (symbol.name.empty())
            throw Error(ErrorKind::malformed, "empty symbol name", at);
        if (variable) {
            symbol.instance_type = data.i32(at + 4);
            symbol.variable_id = data.i32(at + 8);
            symbol.read_side_effect = (symbol.name == "depth" || symbol.name == "layer");
            symbol.write_side_effect =
                symbol.read_side_effect ||
                (symbol.name == "speed" || symbol.name == "direction" || symbol.name == "hspeed" ||
                 symbol.name == "vspeed");
        }
        const auto occurrence_field = at + (variable ? 12U : 4U);
        symbol.occurrences = data.u32(occurrence_field);
        symbol.first_address = data.u32(occurrence_field + 4);
        if (symbol.occurrences > result.instruction_count)
            throw Error(ErrorKind::malformed, "symbol occurrence count exceeds instructions",
                        occurrence_field);
        if (symbol.occurrences == 0 && symbol.first_address != 0xffffffffU)
            throw Error(ErrorKind::malformed, "unused symbol must have sentinel first address",
                        occurrence_field + 4);
        return symbol;
    };
    if (const auto *chunk = package.find_chunk("VARI"); chunk && chunk->size) {
        const auto count = vari_count(*chunk);
        if (count > limits.max_entries)
            throw Error(ErrorKind::unsupported, "variable count exceeds limit", chunk->data_offset);
        result.variables.reserve(count);
        std::array<std::uint8_t, 4080> buf{};
        constexpr std::size_t batch_records = buf.size() / 20;
        for (std::size_t base = 0; base < count; base += batch_records) {
            const auto batch = std::min(batch_records, count - base);
            const auto offset = chunk->data_offset + 12 + base * 20;
            package.read_into(offset, std::span<std::uint8_t>(buf.data(), batch * 20));
            const BinaryView data(std::span<const std::uint8_t>(buf.data(), batch * 20), offset);
            for (std::size_t i = 0; i < batch; ++i)
                result.variables.push_back(read_symbol(data, i * 20, true));
        }
    }
    if (const auto *chunk = package.find_chunk("FUNC"); chunk && chunk->size) {
        const auto count = func_count(*chunk);
        result.functions.reserve(count);
        std::array<std::uint8_t, 4080> buf{};
        constexpr std::size_t batch_records = buf.size() / 12;
        for (std::size_t base = 0; base < count; base += batch_records) {
            const auto batch = std::min(batch_records, count - base);
            const auto offset = chunk->data_offset + 4 + base * 12;
            package.read_into(offset, std::span<std::uint8_t>(buf.data(), batch * 12));
            const BinaryView local(std::span<const std::uint8_t>(buf.data(), batch * 12), offset);
            for (std::size_t i = 0; i < batch; ++i)
                result.functions.push_back(read_symbol(local, i * 12, false));
        }
        // FUNC local records aren't part of chain resolution
    }
    auto is_func_site = [&](std::size_t addr) -> bool {
        if (lazy_programs) {
            const auto found =
                std::lower_bound(result.reference_addresses.begin(), result.reference_addresses.end(), addr);
            if (found == result.reference_addresses.end() || *found != addr)
                return false;
            const auto ref_idx = static_cast<std::size_t>(found - result.reference_addresses.begin());
            const auto site_symbol = site_values[ref_idx];
            return (site_symbol & reference_site_flag) != 0 && (site_symbol & reference_variable_flag) == 0;
        }
        const Instruction *ins = find_instruction(addr);
        return ins && function_reference(*ins, version);
    };
    auto resolve = [&](const std::vector<PackageSymbol> &symbols, bool variable) {
        auto &bindings = variable ? result.variable_at : result.function_at;
        for (std::size_t id = 0; id < symbols.size(); ++id) {
            const auto &symbol = symbols[id];
            std::size_t address = symbol.first_address;
            if (version == 17 && !variable && symbol.occurrences > 0 && !is_func_site(address)) {
                if (address < 4)
                    throw Error(ErrorKind::malformed, "function reference precedes its instruction", address);
                address -= 4;
            }
            for (std::size_t n = 0; n < symbol.occurrences; ++n) {
                Instruction *instruction = nullptr;
                std::uint32_t next = 0;
                if (lazy_programs) {
                    const auto found = std::lower_bound(result.reference_addresses.begin(),
                                                        result.reference_addresses.end(), address);
                    if (found == result.reference_addresses.end() || *found != address)
                        throw Error(ErrorKind::malformed, "reference chain does not target an instruction",
                                    address);
                    const auto ref_idx =
                        static_cast<std::size_t>(found - result.reference_addresses.begin());
                    auto &site_symbol = site_values[ref_idx];
                    if ((site_symbol & reference_site_flag) == 0 ||
                        ((site_symbol & reference_variable_flag) != 0) != variable)
                        throw Error(ErrorKind::malformed, "reference chain targets wrong instruction kind",
                                    address);
                    if (site_symbol < reference_variable_flag)
                        throw Error(ErrorKind::malformed, "reference chain overlaps another occurrence",
                                    address);
                    if (id >= reference_variable_flag)
                        throw Error(ErrorKind::unsupported, "symbol ID exceeds compact reference range",
                                    address);
                    next = site_symbol & reference_operand_mask;
                    site_symbol = static_cast<std::uint32_t>(id);
                } else {
                    instruction = find_instruction(address);
                    if (!instruction)
                        throw Error(ErrorKind::malformed, "reference chain does not target an instruction",
                                    address);
                    const bool variable_op = variable_reference(*instruction);
                    const bool function_op = function_reference(*instruction, version);
                    const bool has_ref = instruction->has_reference() ||
                                         (!variable && optional_function_reference(*instruction, version));
                    if (!has_ref || (variable ? !variable_op : !function_op))
                        throw Error(ErrorKind::malformed, "reference chain targets wrong instruction kind",
                                    address);
                    if (instruction->symbol_id != Instruction::no_symbol)
                        throw Error(ErrorKind::malformed, "reference chain overlaps another occurrence",
                                    address);
                    next = instruction->reference_value();
                    instruction->symbol_id = static_cast<std::uint32_t>(id);
                }
                if (retain_audit_maps)
                    bindings.emplace(address, id);
                if (n + 1 < symbol.occurrences) {
                    next &= 0x07ffffffU;
                    if (next == 0 || next % 4 != 0 || next > package.size() ||
                        address > package.size() - next)
                        throw Error(ErrorKind::malformed, "invalid reference chain displacement",
                                    address + 4);
                    address += next;
                } else {
                    const auto string_id = next & 0xffffffU;
                    if (version != 17 && (string_id >= package.strings().size() ||
                                          package.string_at(string_id) != symbol.name))
                        throw Error(ErrorKind::malformed,
                                    "reference chain terminal name does not match symbol", address + 4);
                }
            }
        }
    };
    resolve(result.variables, true);
    resolve(result.functions, false);
    result.reference_addresses.shrink_to_fit();
    if (lazy_programs) {
        constexpr auto compact_no_symbol = std::numeric_limits<LinkedPackage::ReferenceSymbol>::max();
        result.reference_symbols.resize(site_values.size());
        for (std::size_t i = 0; i < site_values.size(); ++i) {
            auto symbol = site_values[i];
            if (symbol >= reference_variable_flag) {
                const bool is_optional = (optional_bits[i >> 3] & (1U << (i & 7))) != 0;
                if (!is_optional)
                    throw Error(ErrorKind::malformed,
                                "variable or function instruction missing from symbol chains",
                                result.reference_addresses[i]);
                symbol = Instruction::no_symbol;
            }
            if (symbol == Instruction::no_symbol) {
                result.reference_symbols[i] = compact_no_symbol;
            } else {
                if (symbol >= compact_no_symbol)
                    throw Error(ErrorKind::unsupported, "symbol ID exceeds compact reference range",
                                result.reference_addresses[i]);
                result.reference_symbols[i] = static_cast<LinkedPackage::ReferenceSymbol>(symbol);
            }
        }
        std::vector<std::uint32_t>().swap(site_values);
        result.reference_symbols.shrink_to_fit();
        std::vector<std::uint8_t>().swap(optional_bits);
        result.lazy_programs = true;
        result.release_programs();
    } else {
        for (const auto &program : result.programs)
            for (const auto &ins : program.instructions) {
                const auto address = program.origin + ins.offset;
                if (ins.opcode() == Opcode::call && ins.symbol_id == Instruction::no_symbol)
                    throw Error(ErrorKind::malformed, "CALL missing from FUNC chains", address);
                if (variable_reference(ins) && ins.symbol_id == Instruction::no_symbol)
                    throw Error(ErrorKind::malformed, "variable instruction missing from VARI chains", address);
                if (function_reference(ins, version) && ins.symbol_id == Instruction::no_symbol &&
                    !optional_function_reference(ins, version))
                    throw Error(ErrorKind::malformed, "function instruction missing from FUNC chains", address);
            }
    }
    return result;
}
Instruction LinkedPackage::decode_streamed_instruction(const Package &package,
                                                       std::size_t code_index,
                                                       std::size_t pc,
                                                       std::vector<std::uint8_t> &window,
                                                       std::size_t &window_offset) const {
    const auto program_index = shared_code ? code_to_program.at(code_index) : code_index;
    const auto &target = programs.at(program_index);
    if (pc + 4 > target.byte_length)
        throw Error(ErrorKind::malformed, "streamed pc outside code bounds", target.origin + pc);
    constexpr std::size_t kWindowBytes = 16384;
    if (window.empty() || pc < window_offset ||
        std::min(pc + 12, target.byte_length) > window_offset + window.size()) {
        const auto actual_code = shared_code ? program_code_entries.at(program_index) : code_index;
        const auto &code_entry = package.code().at(actual_code);
        window_offset = pc & ~std::size_t{255};
        const auto want = std::min(kWindowBytes, target.byte_length - window_offset);
        window.resize(want);
        package.read_into(code_entry.bytecode_offset + window_offset, window);
    }
    const BinaryView view(window, target.origin + window_offset);
    Instruction ins =
        decode_one(view, pc, target.byte_length, target.bytecode_version, window_offset);
    const auto range = program_reference_ranges.at(program_index);
    const auto begin = reference_addresses.begin() + static_cast<std::ptrdiff_t>(range.offset);
    const auto end = begin + static_cast<std::ptrdiff_t>(range.count);
    const auto address = static_cast<std::uint32_t>(target.origin + pc);
    const auto found = std::lower_bound(begin, end, address);
    if (found != end && *found == address) {
        const auto sym = reference_symbols[static_cast<std::size_t>(found - reference_addresses.begin())];
        if (sym != std::numeric_limits<ReferenceSymbol>::max())
            ins.symbol_id = sym;
    }
    return ins;
}
Program &LinkedPackage::program(const Package &package, std::size_t index) {
    const auto program_index = shared_code ? code_to_program.at(index) : index;
    if (lazy_programs) {
        recent_programs[recent_program_cursor] = program_index;
        recent_program_cursor = (recent_program_cursor + 1) % recent_programs.size();
        recent_program_count = std::min(recent_program_count + 1, recent_programs.size());
    }
    auto &target = programs.at(program_index);
    if (!lazy_programs || !target.instructions.empty() || target.byte_length == 0)
        return target;
    const auto code_index = shared_code ? program_code_entries.at(program_index) : index;
#if REGML_DSI
    const bool trace_big = target.byte_length > 65536;
    if (trace_big) {
        std::printf("prog %zu: read %zu...\n", code_index, target.byte_length);
        std::fflush(stdout);
    }
#endif
    const auto bytes = package.code_bytes(code_index);
#if REGML_DSI
    if (trace_big) {
        std::printf("prog %zu: decode...\n", code_index);
        std::fflush(stdout);
    }
#endif
    auto decoded = decode(BinaryView(bytes, target.origin), target.bytecode_version, {1'000'000, false});
#if REGML_DSI
    if (trace_big) {
        std::printf("prog %zu: bind %zu ins...\n", code_index, decoded.instructions.size());
        std::fflush(stdout);
    }
#endif
    if (program_index >= program_reference_ranges.size())
        throw Error(ErrorKind::malformed, "program has no compact reference range", target.origin);
    const auto range = program_reference_ranges[program_index];
    if (range.offset > reference_symbols.size() || range.count > reference_symbols.size() - range.offset)
        throw Error(ErrorKind::malformed, "compact program reference range is invalid", target.origin);
    if (range.offset > reference_addresses.size() || range.count > reference_addresses.size() - range.offset)
        throw Error(ErrorKind::malformed, "compact program reference addresses are invalid", target.origin);
    auto binding = static_cast<std::size_t>(range.offset);
    const auto binding_end = binding + range.count;
    for (auto &ins : decoded.instructions) {
        const auto address = static_cast<std::uint32_t>(decoded.origin + ins.offset);
        if (binding < binding_end && reference_addresses[binding] < address)
            throw Error(ErrorKind::malformed, "compact program reference misses an instruction", address);
        if (binding < binding_end && reference_addresses[binding] == address) {
            const auto symbol = reference_symbols[binding];
            if (symbol != std::numeric_limits<ReferenceSymbol>::max())
                ins.symbol_id = symbol;
            ++binding;
        } else if ((ins.opcode() == Opcode::call || variable_reference(ins)) &&
                   !optional_function_reference(ins, target.bytecode_version)) {
            throw Error(ErrorKind::malformed, "decoded code is missing a compact symbol reference", address);
        }
    }
    if (binding != binding_end)
        throw Error(ErrorKind::malformed, "decoded code has fewer references than its compact table",
                    target.origin);
    target = std::move(decoded);
    decoded_program_bytes += target.instructions.capacity() * sizeof(Instruction) +
                             target.index_by_word.capacity() * sizeof(std::uint32_t);
    return target;
}
void LinkedPackage::release_program(std::size_t program_index) {
    if (!lazy_programs || program_index >= programs.size())
        return;
    auto &target = programs[program_index];
    const auto bytes = target.instructions.capacity() * sizeof(Instruction) +
                       target.index_by_word.capacity() * sizeof(std::uint32_t);
    std::vector<Instruction>().swap(target.instructions);
    std::vector<std::uint32_t>().swap(target.index_by_word);
    decoded_program_bytes = bytes > decoded_program_bytes ? 0 : decoded_program_bytes - bytes;
}
void LinkedPackage::release_programs(std::span<const std::size_t> active_programs) {
    if (!lazy_programs)
        return;
#if REGML_WII || REGML_DSI || REGML_LOW_MEMORY
#if REGML_DSI
    constexpr std::size_t retained_program_limit = 1024 * 1024;
#else
    constexpr std::size_t retained_program_limit = 1024 * 1024;
#endif
    if (decoded_program_bytes <= retained_program_limit)
        return;
    std::array<std::size_t, 192> retained{};
    std::size_t retained_count = 0, retained_bytes = 0;
    auto retain = [&](std::size_t index, bool required) {
        if (index >= programs.size() ||
            std::find(retained.begin(), retained.begin() + static_cast<std::ptrdiff_t>(retained_count),
                      index) != retained.begin() + static_cast<std::ptrdiff_t>(retained_count))
            return;
        const auto &program = programs[index];
        const auto bytes = program.instructions.capacity() * sizeof(Instruction) +
                           program.index_by_word.capacity() * sizeof(std::uint32_t);
        if (!bytes || (!required && (retained_bytes >= retained_program_limit ||
                                     bytes > retained_program_limit - retained_bytes)))
            return;
        retained[retained_count++] = index;
        retained_bytes += bytes;
    };
    for (const auto index : active_programs)
        retain(index, true);
    for (std::size_t age = 0; age < recent_program_count; ++age) {
        const auto slot = (recent_program_cursor + recent_programs.size() - 1 - age) % recent_programs.size();
        retain(recent_programs[slot], false);
    }
    std::sort(retained.begin(), retained.begin() + static_cast<std::ptrdiff_t>(retained_count));
    for (std::size_t i = 0; i < programs.size(); ++i)
        if (!programs[i].instructions.empty() &&
            !std::binary_search(retained.begin(),
                                retained.begin() + static_cast<std::ptrdiff_t>(retained_count), i))
            release_program(i);
#else
    for (std::size_t i = 0; i < programs.size(); ++i)
        release_program(i);
#endif
}
} // namespace regml
