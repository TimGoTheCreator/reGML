#pragma once
#include "bit_cast.hpp"
#include "decoder.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>
namespace regml {
struct ArrayValue;
struct PackageString {
    std::string_view value;
    bool operator==(const PackageString &) const = default;
};
struct FunctionReference {
    std::uint32_t symbol_id = 0;
};
struct StructValue;
// GML structs are owned and copied by the VM thread. A small intrusive pointer
// avoids atomic shared_ptr refcounts in the Wii U runtime.
class StructPtr {
  public:
    StructPtr() = default;
    explicit StructPtr(StructValue *value) noexcept : value_(value) {}
    StructPtr(const StructPtr &other) noexcept;
    StructPtr(StructPtr &&other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
    ~StructPtr();
    StructPtr &operator=(StructPtr other) noexcept {
        std::swap(value_, other.value_);
        return *this;
    }
    StructValue *get() const noexcept { return value_; }
    StructValue &operator*() const noexcept { return *value_; }
    StructValue *operator->() const noexcept { return value_; }
    explicit operator bool() const noexcept { return value_ != nullptr; }

  private:
    friend class Value;
    StructValue *value_ = nullptr;
};
struct CallableValue;
// GML callables are created, copied, and invoked by the VM thread only.
// Keep their reference count non-atomic for console targets where atomic
// shared_ptr increments are not reliably emulated.
class CallablePtr {
  public:
    CallablePtr() = default;
    explicit CallablePtr(CallableValue *value) noexcept : value_(value) {}
    CallablePtr(const CallablePtr &other) noexcept;
    CallablePtr(CallablePtr &&other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
    ~CallablePtr();
    CallablePtr &operator=(CallablePtr other) noexcept {
        std::swap(value_, other.value_);
        return *this;
    }
    CallableValue *get() const noexcept { return value_; }
    CallableValue &operator*() const noexcept { return *value_; }
    CallableValue *operator->() const noexcept { return value_; }
    explicit operator bool() const noexcept { return value_ != nullptr; }

  private:
    friend class Value;
    CallableValue *value_ = nullptr;
};
// not thread safe; the VM thread owns the arrays
class ArrayPtr {
  public:
    ArrayPtr() = default;
    explicit ArrayPtr(ArrayValue *value) noexcept;
    ArrayPtr(const ArrayPtr &other) noexcept;
    ArrayPtr(ArrayPtr &&other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
    ~ArrayPtr();
    ArrayPtr &operator=(ArrayPtr other) noexcept {
        std::swap(value_, other.value_);
        return *this;
    }
    ArrayValue *get() const noexcept { return value_; }
    ArrayValue *operator->() const noexcept { return value_; }
    ArrayValue &operator*() const noexcept { return *value_; }
    explicit operator bool() const noexcept { return value_ != nullptr; }
    std::size_t use_count() const noexcept;

  private:
    friend class Value;
    ArrayValue *value_ = nullptr;
};
struct HeapString {
    std::size_t references = 1;
    std::string str;
};
struct PkgStringBox {
    std::size_t references = 1;
    std::string_view value;
};
class Value {
  public:
    static constexpr std::uint64_t kNanBoxPrefix = 0xFFF8'0000'0000'0000ULL;
    static constexpr std::uint64_t kCanonicalNaN = 0x7FF8'0000'0000'0000ULL;
    static constexpr std::uint64_t kTagMask = 0x0007'0000'0000'0000ULL;
    static constexpr std::uint64_t kPayloadMask = 0x0000'FFFF'FFFF'FFFFULL;
    static constexpr std::uint64_t kTagImm = 0ULL << 48;
    static constexpr std::uint64_t kTagString = 1ULL << 48;
    static constexpr std::uint64_t kTagPkgString = 2ULL << 48;
    static constexpr std::uint64_t kTagArray = 3ULL << 48;
    static constexpr std::uint64_t kTagCallable = 4ULL << 48;
    static constexpr std::uint64_t kTagStruct = 5ULL << 48;

    static constexpr std::uint64_t kImmMonostate = kNanBoxPrefix | kTagImm | 0ULL;
    static constexpr std::uint64_t kImmFalse = kNanBoxPrefix | kTagImm | 1ULL;
    static constexpr std::uint64_t kImmTrue = kNanBoxPrefix | kTagImm | 2ULL;
    static constexpr std::uint64_t kImmInt32Subtag = 1ULL << 32;
    static constexpr std::uint64_t kImmFuncRefSubtag = 2ULL << 32;
    static constexpr std::uint64_t kImmPkgEmpty = kNanBoxPrefix | kTagImm | (3ULL << 32);
    static constexpr std::uint64_t kImmPkgCharSubtag = 4ULL << 32;
    static constexpr std::uint64_t kImmSubtagMask = 0x0000'000F'0000'0000ULL;

    Value() noexcept : bits_(kNanBoxPrefix | kTagImm | kImmInt32Subtag) {}
    Value(std::int32_t v) noexcept
        : bits_(kNanBoxPrefix | kTagImm | kImmInt32Subtag | static_cast<std::uint32_t>(v)) {}
    template <class T = int>
    requires(std::is_same_v<T, int> && !std::is_same_v<int, std::int32_t>)
    Value(T v) noexcept : Value(static_cast<std::int32_t>(v)) {}
    Value(double v) noexcept
        : bits_(std::isnan(v) ? kCanonicalNaN : bit_cast<std::uint64_t>(v)) {}
    Value(bool v) noexcept : bits_(v ? kImmTrue : kImmFalse) {}
    Value(std::monostate) noexcept : bits_(kImmMonostate) {}
    Value(FunctionReference v) noexcept
        : bits_(kNanBoxPrefix | kTagImm | kImmFuncRefSubtag | static_cast<std::uint32_t>(v.symbol_id)) {}
    Value(std::string v)
        : bits_(kNanBoxPrefix | kTagString |
                (reinterpret_cast<std::uintptr_t>(new HeapString{1, std::move(v)}) & kPayloadMask)) {}
    Value(const char *v) : Value(std::string(v ? v : "")) {}
    Value(std::string_view v) : Value(std::string(v)) {}
    Value(PackageString v) {
        if (v.value.empty()) {
            bits_ = kImmPkgEmpty;
        } else if (v.value.size() == 1) {
            bits_ = kNanBoxPrefix | kTagImm | kImmPkgCharSubtag |
                    static_cast<std::uint64_t>(static_cast<unsigned char>(v.value[0]));
        } else {
            bits_ = kNanBoxPrefix | kTagPkgString |
                    (reinterpret_cast<std::uintptr_t>(new PkgStringBox{1, v.value}) & kPayloadMask);
        }
    }
    inline Value(ArrayPtr v) noexcept;
    inline Value(CallablePtr v) noexcept;
    inline Value(StructPtr v) noexcept;

    Value(const Value &other) noexcept : bits_(other.bits_) {
        if (needs_rc())
            retain();
    }
    Value(Value &&other) noexcept : bits_(std::exchange(other.bits_, kImmMonostate)) {}
    ~Value() {
        if (needs_rc())
            release();
    }
    Value &operator=(const Value &other) noexcept {
        if (this != &other) {
            if (other.needs_rc())
                other.retain();
            if (needs_rc())
                release();
            bits_ = other.bits_;
        }
        return *this;
    }
    Value &operator=(Value &&other) noexcept {
        if (this != &other) {
            if (needs_rc())
                release();
            bits_ = std::exchange(other.bits_, kImmMonostate);
        }
        return *this;
    }

    [[nodiscard]] bool is_boxed() const noexcept { return (bits_ & kNanBoxPrefix) == kNanBoxPrefix; }
    [[nodiscard]] std::uint64_t tag() const noexcept { return bits_ & kTagMask; }
    [[nodiscard]] bool is_double() const noexcept { return !is_boxed(); }
    [[nodiscard]] bool is_int32() const noexcept {
        return is_boxed() && tag() == kTagImm && (bits_ & kImmSubtagMask) == kImmInt32Subtag;
    }
    [[nodiscard]] bool is_bool() const noexcept { return bits_ == kImmFalse || bits_ == kImmTrue; }
    [[nodiscard]] bool is_monostate() const noexcept { return bits_ == kImmMonostate; }
    [[nodiscard]] bool is_func_ref() const noexcept {
        return is_boxed() && tag() == kTagImm && (bits_ & kImmSubtagMask) == kImmFuncRefSubtag;
    }
    [[nodiscard]] bool is_heap_string() const noexcept { return is_boxed() && tag() == kTagString; }
    [[nodiscard]] bool is_pkg_string() const noexcept {
        return (is_boxed() && tag() == kTagPkgString) || bits_ == kImmPkgEmpty ||
               (is_boxed() && tag() == kTagImm && (bits_ & kImmSubtagMask) == kImmPkgCharSubtag);
    }
    [[nodiscard]] bool is_string() const noexcept { return is_heap_string() || is_pkg_string(); }
    [[nodiscard]] bool is_array() const noexcept { return is_boxed() && tag() == kTagArray; }
    [[nodiscard]] bool is_callable() const noexcept { return is_boxed() && tag() == kTagCallable; }
    [[nodiscard]] bool is_struct() const noexcept { return is_boxed() && tag() == kTagStruct; }

    [[nodiscard]] std::int32_t as_int32() const noexcept { return static_cast<std::int32_t>(bits_ & 0xFFFF'FFFFULL); }
    [[nodiscard]] double as_double() const noexcept { return bit_cast<double>(bits_); }
    [[nodiscard]] bool as_bool() const noexcept { return bits_ == kImmTrue; }
    [[nodiscard]] FunctionReference as_func_ref() const noexcept {
        return FunctionReference{static_cast<std::uint32_t>(bits_ & 0xFFFF'FFFFULL)};
    }
    [[nodiscard]] const std::string &as_heap_string() const noexcept {
        return reinterpret_cast<const HeapString *>(static_cast<std::uintptr_t>(bits_ & kPayloadMask))->str;
    }
    [[nodiscard]] PackageString as_pkg_string() const noexcept {
        if (bits_ == kImmPkgEmpty)
            return PackageString{std::string_view{}};
        if (tag() == kTagImm) {
            static constexpr std::array<char, 256> kByteChars = [] {
                std::array<char, 256> t{};
                for (std::size_t i = 0; i < 256; ++i)
                    t[i] = static_cast<char>(i);
                return t;
            }();
            return PackageString{std::string_view(&kByteChars[static_cast<unsigned char>(bits_ & 0xFFU)], 1)};
        }
        return PackageString{
            reinterpret_cast<const PkgStringBox *>(static_cast<std::uintptr_t>(bits_ & kPayloadMask))->value};
    }
    [[nodiscard]] std::string_view as_string_view() const noexcept {
        if (is_heap_string())
            return as_heap_string();
        if (is_pkg_string())
            return as_pkg_string().value;
        return {};
    }
    [[nodiscard]] ArrayValue *raw_array() const noexcept {
        return reinterpret_cast<ArrayValue *>(static_cast<std::uintptr_t>(bits_ & kPayloadMask));
    }
    [[nodiscard]] CallableValue *raw_callable() const noexcept {
        return reinterpret_cast<CallableValue *>(static_cast<std::uintptr_t>(bits_ & kPayloadMask));
    }
    [[nodiscard]] StructValue *raw_struct() const noexcept {
        return reinterpret_cast<StructValue *>(static_cast<std::uintptr_t>(bits_ & kPayloadMask));
    }

    [[nodiscard]] std::size_t index() const noexcept {
        if (is_double()) return 1;
        switch (tag()) {
        case kTagImm:
            if (is_int32()) return 0;
            if (is_bool()) return 2;
            if (is_monostate()) return 5;
            if (is_func_ref()) return 7;
            return 4;
        case kTagString: return 3;
        case kTagPkgString: return 4;
        case kTagArray: return 6;
        case kTagCallable: return 8;
        case kTagStruct: return 9;
        default: return 5;
        }
    }

    bool operator==(const Value &other) const noexcept {
        if (is_double())
            return other.is_double() && as_double() == other.as_double();
        if (other.is_double())
            return false;
        if (bits_ == other.bits_)
            return true;
        if (is_heap_string() && other.is_heap_string())
            return as_heap_string() == other.as_heap_string();
        if (is_pkg_string() && other.is_pkg_string())
            return as_pkg_string() == other.as_pkg_string();
        return false;
    }

    [[nodiscard]] std::uint64_t raw_bits() const noexcept { return bits_; }
    static Value from_raw_bits(std::uint64_t bits) noexcept {
        Value v;
        v.bits_ = bits;
        return v;
    }
    static void retain_raw_bits(std::uint64_t bits) noexcept {
        Value v;
        v.bits_ = bits;
        if (v.needs_rc())
            v.retain();
        v.bits_ = kImmMonostate;
    }
    static void release_raw_bits(std::uint64_t bits) noexcept {
        Value v;
        v.bits_ = bits;
        // ~Value() releases if needs_rc()
    }

  private:
    std::uint64_t bits_ = 0;

    [[nodiscard]] bool needs_rc() const noexcept { return is_boxed() && tag() != kTagImm; }
    inline void retain() const noexcept;
    inline void release() noexcept;
};
static_assert(sizeof(Value) == 8);
struct CallableValue {
    std::size_t references = 1;
    std::function<Value(std::span<const Value>, std::optional<int>)> invoke;
    std::uint32_t symbol_id = Instruction::no_symbol;
    StructPtr bound_struct;
    StructPtr properties;
    bool bound = false;
};
inline CallablePtr::CallablePtr(const CallablePtr &other) noexcept : value_(other.value_) {
    if (value_)
        ++value_->references;
}
inline CallablePtr::~CallablePtr() {
    if (value_ && --value_->references == 0)
        delete value_;
}
inline CallablePtr make_callable() {
    return CallablePtr{new CallableValue};
}
inline bool value_is_string(const Value &value) noexcept {
    return value.is_string();
}
inline std::string_view value_string_view(const Value &value) noexcept {
    return value.as_string_view();
}
struct ArrayValue {
    ArrayValue() = default;
    ArrayValue(const ArrayValue &other) : elements(other.elements), row_lengths(other.row_lengths) {}
    ArrayValue &operator=(const ArrayValue &other) {
        if (this != &other) {
            elements = other.elements;
            row_lengths = other.row_lengths;
        }
        return *this;
    }
    class Elements {
      public:
        Value *find(std::int32_t index) noexcept {
            if (index >= 0 && static_cast<std::size_t>(index) < dense_.size()) {
                const auto position = static_cast<std::size_t>(index);
                return present_[position] != 0 ? &dense_[position] : nullptr;
            }
            const auto found = sparse_.find(index);
            return found == sparse_.end() ? nullptr : &found->second;
        }
        const Value *find(std::int32_t index) const noexcept {
            if (index >= 0 && static_cast<std::size_t>(index) < dense_.size()) {
                const auto position = static_cast<std::size_t>(index);
                return present_[position] != 0 ? &dense_[position] : nullptr;
            }
            const auto found = sparse_.find(index);
            return found == sparse_.end() ? nullptr : &found->second;
        }
        Value &operator[](std::int32_t index) {
            if (dense_candidate(index)) {
                const auto position = static_cast<std::size_t>(index);
                if (position >= dense_.size()) {
                    dense_.resize(position + 1);
                    present_.resize(position + 1);
                }
                if (present_[position] == 0) {
                    present_[position] = 1;
                    ++dense_count_;
                }
                return dense_[position];
            }
            return sparse_[index];
        }
        Value &at(std::int32_t index) {
            if (auto *value = find(index))
                return *value;
            throw std::out_of_range("array element not found");
        }
        const Value &at(std::int32_t index) const {
            if (const auto *value = find(index))
                return *value;
            throw std::out_of_range("array element not found");
        }
        void emplace(std::int32_t index, const Value &value) {
            if (!find(index))
                (*this)[index] = value;
        }
        bool contains(std::int32_t index) const noexcept { return find(index) != nullptr; }
        std::size_t size() const noexcept { return dense_count_ + sparse_.size(); }
        void erase(std::int32_t index) {
            if (index >= 0 && static_cast<std::size_t>(index) < dense_.size()) {
                const auto position = static_cast<std::size_t>(index);
                if (present_[position] != 0) {
                    dense_[position] = std::monostate{};
                    present_[position] = 0;
                    --dense_count_;
                }
                return;
            }
            sparse_.erase(index);
        }
        void reserve_dense(std::size_t count) {
            const auto reserved = std::min(count, dense_index_limit_);
            dense_.reserve(reserved);
            present_.reserve(reserved);
        }
        template <class Function> void for_each(Function &&function) const {
            for (std::size_t i = 0; i < dense_.size(); ++i)
                if (present_[i])
                    function(static_cast<std::int32_t>(i), dense_[i]);
            for (const auto &[index, value] : sparse_)
                function(index, value);
        }

      private:
#if REGML_WII || REGML_DSI || REGML_LOW_MEMORY
        static constexpr std::size_t dense_index_limit_ = 262144;
#else
        static constexpr std::size_t dense_index_limit_ = 1'000'000;
#endif
        std::vector<Value> dense_;
        std::vector<std::uint8_t> present_;
        std::unordered_map<std::int32_t, Value> sparse_;
        std::size_t dense_count_ = 0;

        bool dense_candidate(std::int32_t index) const noexcept {
            return index >= 0 && static_cast<std::size_t>(index) < dense_index_limit_ &&
                   static_cast<std::size_t>(index) <= dense_.size() + 1024;
        }
    } elements;
    std::unordered_map<std::int32_t, std::int32_t> row_lengths;

  private:
    friend class ArrayPtr;
    friend class Value;
    template <class T> friend auto value_get_if(const Value *v) noexcept;
    template <class T> friend T value_get(const Value &v);
    std::size_t references_ = 0;
};
inline ArrayPtr::ArrayPtr(ArrayValue *value) noexcept : value_(value) {
    if (value_)
        ++value_->references_;
}
inline ArrayPtr::ArrayPtr(const ArrayPtr &other) noexcept : ArrayPtr(other.value_) {}
inline ArrayPtr::~ArrayPtr() {
    if (value_ && --value_->references_ == 0)
        delete value_;
}
inline std::size_t ArrayPtr::use_count() const noexcept {
    return value_ ? value_->references_ : 0;
}
struct VariableStoreHash {
    using is_transparent = void;
    [[nodiscard]] std::size_t operator()(std::string_view value) const noexcept {
        return std::hash<std::string_view>{}(value);
    }
};
class VariableStore : public std::unordered_map<std::string_view, Value, VariableStoreHash, std::equal_to<>> {
    using Base = std::unordered_map<std::string_view, Value, VariableStoreHash, std::equal_to<>>;
    // callers can copy stores out of a session, so keep the shared key strings
    // around until the program exits
    static const std::string &intern(std::string_view key) {
        static std::unordered_set<std::string, VariableStoreHash, std::equal_to<>> keys;
        static std::mutex keys_mutex;
        const std::lock_guard lock(keys_mutex);
        const auto found = keys.find(std::string(key));
        return found == keys.end() ? *keys.emplace(key).first : *found;
    }

  public:
    using Base::Base;
    using Base::operator=;

    Value &at(std::string_view key) {
        const auto found = this->find(key);
        if (found == this->end())
            throw std::out_of_range("variable not found");
        return found->second;
    }
    const Value &at(std::string_view key) const {
        const auto found = this->find(key);
        if (found == this->end())
            throw std::out_of_range("variable not found");
        return found->second;
    }
    Value &at(const char *key) { return at(std::string_view(key)); }
    const Value &at(const char *key) const { return at(std::string_view(key)); }

    Value &operator[](std::string_view key) {
        const auto found = this->find(key);
        if (found != this->end())
            return found->second;
        return this->try_emplace(intern(key)).first->second;
    }
    Value &operator[](const char *key) { return (*this)[std::string_view(key)]; }
    std::pair<iterator, bool> emplace(std::string_view key, Value value) {
        return this->try_emplace(intern(key), std::move(value));
    }
};
struct StructValue {
    std::size_t references = 1;
    VariableStore variables;
    StructPtr static_parent;
};
inline StructPtr::StructPtr(const StructPtr &other) noexcept : value_(other.value_) {
    if (value_)
        ++value_->references;
}
inline StructPtr::~StructPtr() {
    if (value_ && --value_->references == 0)
        delete value_;
}
inline StructPtr make_struct() {
    return StructPtr{new StructValue};
}
inline Value::Value(ArrayPtr v) noexcept
    : bits_(kNanBoxPrefix | kTagArray |
            (reinterpret_cast<std::uintptr_t>(std::exchange(v.value_, nullptr)) & kPayloadMask)) {}
inline Value::Value(CallablePtr v) noexcept
    : bits_(kNanBoxPrefix | kTagCallable |
            (reinterpret_cast<std::uintptr_t>(std::exchange(v.value_, nullptr)) & kPayloadMask)) {}
inline Value::Value(StructPtr v) noexcept
    : bits_(kNanBoxPrefix | kTagStruct |
            (reinterpret_cast<std::uintptr_t>(std::exchange(v.value_, nullptr)) & kPayloadMask)) {}
inline void Value::retain() const noexcept {
    const auto addr = static_cast<std::uintptr_t>(bits_ & kPayloadMask);
    if (!addr)
        return;
    switch (tag()) {
    case kTagString: ++reinterpret_cast<HeapString *>(addr)->references; break;
    case kTagPkgString: ++reinterpret_cast<PkgStringBox *>(addr)->references; break;
    case kTagArray: ++reinterpret_cast<ArrayValue *>(addr)->references_; break;
    case kTagCallable: ++reinterpret_cast<CallableValue *>(addr)->references; break;
    case kTagStruct: ++reinterpret_cast<StructValue *>(addr)->references; break;
    default: break;
    }
}
inline void Value::release() noexcept {
    const auto addr = static_cast<std::uintptr_t>(bits_ & kPayloadMask);
    if (!addr)
        return;
    switch (tag()) {
    case kTagString: {
        auto *p = reinterpret_cast<HeapString *>(addr);
        if (--p->references == 0)
            delete p;
        break;
    }
    case kTagPkgString: {
        auto *p = reinterpret_cast<PkgStringBox *>(addr);
        if (--p->references == 0)
            delete p;
        break;
    }
    case kTagArray: {
        auto *p = reinterpret_cast<ArrayValue *>(addr);
        if (--p->references_ == 0)
            delete p;
        break;
    }
    case kTagCallable: {
        auto *p = reinterpret_cast<CallableValue *>(addr);
        if (--p->references == 0)
            delete p;
        break;
    }
    case kTagStruct: {
        auto *p = reinterpret_cast<StructValue *>(addr);
        if (--p->references == 0)
            delete p;
        break;
    }
    default: break;
    }
}
template <class T> struct ValueBox {
    bool present = false;
    T value{};
    explicit operator bool() const noexcept { return present; }
    const T &operator*() const noexcept { return value; }
    const T *operator->() const noexcept { return &value; }
};
template <class T> [[nodiscard]] inline bool value_holds(const Value &v) noexcept {
    if constexpr (std::is_same_v<T, std::int32_t>) return v.is_int32();
    else if constexpr (std::is_same_v<T, double>) return v.is_double();
    else if constexpr (std::is_same_v<T, bool>) return v.is_bool();
    else if constexpr (std::is_same_v<T, std::string>) return v.is_heap_string();
    else if constexpr (std::is_same_v<T, PackageString>) return v.is_pkg_string();
    else if constexpr (std::is_same_v<T, std::monostate>) return v.is_monostate();
    else if constexpr (std::is_same_v<T, ArrayPtr>) return v.is_array();
    else if constexpr (std::is_same_v<T, FunctionReference>) return v.is_func_ref();
    else if constexpr (std::is_same_v<T, CallablePtr>) return v.is_callable();
    else if constexpr (std::is_same_v<T, StructPtr>) return v.is_struct();
    else static_assert(!sizeof(T), "unsupported Value type");
}
template <class T> [[nodiscard]] inline auto value_get_if(const Value *v) noexcept {
    if constexpr (std::is_same_v<T, std::string>) {
        return (v && v->is_heap_string()) ? &v->as_heap_string() : nullptr;
    } else if constexpr (std::is_same_v<T, std::int32_t>) {
        return (v && v->is_int32()) ? std::optional<std::int32_t>{v->as_int32()} : std::nullopt;
    } else if constexpr (std::is_same_v<T, double>) {
        return (v && v->is_double()) ? std::optional<double>{v->as_double()} : std::nullopt;
    } else if constexpr (std::is_same_v<T, bool>) {
        return (v && v->is_bool()) ? std::optional<bool>{v->as_bool()} : std::nullopt;
    } else if constexpr (std::is_same_v<T, PackageString>) {
        return (v && v->is_pkg_string()) ? std::optional<PackageString>{v->as_pkg_string()} : std::nullopt;
    } else if constexpr (std::is_same_v<T, FunctionReference>) {
        return (v && v->is_func_ref()) ? std::optional<FunctionReference>{v->as_func_ref()} : std::nullopt;
    } else if constexpr (std::is_same_v<T, ArrayPtr>) {
        if (!v || !v->is_array()) return ValueBox<ArrayPtr>{false, {}};
        return ValueBox<ArrayPtr>{true, ArrayPtr{v->raw_array()}};
    } else if constexpr (std::is_same_v<T, CallablePtr>) {
        if (!v || !v->is_callable()) return ValueBox<CallablePtr>{false, {}};
        auto *raw = v->raw_callable();
        if (raw) ++raw->references;
        return ValueBox<CallablePtr>{true, CallablePtr{raw}};
    } else if constexpr (std::is_same_v<T, StructPtr>) {
        if (!v || !v->is_struct()) return ValueBox<StructPtr>{false, {}};
        auto *raw = v->raw_struct();
        if (raw) ++raw->references;
        return ValueBox<StructPtr>{true, StructPtr{raw}};
    } else {
        static_assert(!sizeof(T), "unsupported Value type");
    }
}
template <class T> [[nodiscard]] inline T value_get(const Value &v) {
    if constexpr (std::is_same_v<T, std::int32_t>) {
        if (v.is_int32()) return v.as_int32();
    } else if constexpr (std::is_same_v<T, double>) {
        if (v.is_double()) return v.as_double();
    } else if constexpr (std::is_same_v<T, bool>) {
        if (v.is_bool()) return v.as_bool();
    } else if constexpr (std::is_same_v<T, std::string>) {
        if (v.is_heap_string()) return v.as_heap_string();
    } else if constexpr (std::is_same_v<T, PackageString>) {
        if (v.is_pkg_string()) return v.as_pkg_string();
    } else if constexpr (std::is_same_v<T, FunctionReference>) {
        if (v.is_func_ref()) return v.as_func_ref();
    } else if constexpr (std::is_same_v<T, ArrayPtr>) {
        if (v.is_array()) {
            return ArrayPtr{v.raw_array()};
        }
    } else if constexpr (std::is_same_v<T, CallablePtr>) {
        if (v.is_callable()) {
            auto *raw = v.raw_callable();
            if (raw) ++raw->references;
            return CallablePtr{raw};
        }
    } else if constexpr (std::is_same_v<T, StructPtr>) {
        if (v.is_struct()) {
            auto *raw = v.raw_struct();
            if (raw) ++raw->references;
            return StructPtr{raw};
        }
    }
    throw std::bad_variant_access{};
}
template <class T, class... Ts>
[[nodiscard]] inline bool value_holds(const std::variant<Ts...> &v) noexcept {
    return std::holds_alternative<T>(v);
}
template <class T, class... Ts>
[[nodiscard]] inline const T *value_get_if(const std::variant<Ts...> *v) noexcept {
    return std::get_if<T>(v);
}
template <class T, class... Ts>
[[nodiscard]] inline T *value_get_if(std::variant<Ts...> *v) noexcept {
    return std::get_if<T>(v);
}
template <class T, class... Ts>
[[nodiscard]] inline const T &value_get(const std::variant<Ts...> &v) {
    return std::get<T>(v);
}
enum class VariableScope { local, self, global };
struct VariableBinding {
    VariableScope scope;
    std::string name;
};
// these offsets point to instructions, not words in the occurrence chain
struct VmBindings {
    std::unordered_map<std::size_t, VariableBinding> variables;
    std::unordered_map<std::size_t, std::string> functions;
    std::unordered_map<std::uint32_t, std::string> strings;
};
struct ExecutionContext {
    const VmBindings *bindings = nullptr;
    VariableStore locals;
    VariableStore *self = nullptr;
    VariableStore *globals = nullptr;
    std::function<Value(std::string_view, std::span<const Value>)> call_builtin;
};
struct VmOptions {
    std::size_t instruction_budget = 100'000;
    std::size_t max_stack_values = 4096;
    std::function<void(const Instruction &, std::span<const Value>)> trace;
};
struct VmResult {
    std::optional<Value> returned;
    std::size_t instructions_executed = 0;
    std::size_t peak_stack_values = 0;
};
VmResult execute_numeric(const Program &program, VmOptions options = {});
VmResult execute(const Program &program, ExecutionContext &context, VmOptions options = {});
double value_number(const Value &value);
bool value_truthy(const Value &value);
std::string value_text(const Value &value);
bool compare_numbers(double left, double right, std::uint8_t kind, double epsilon = 0.00001);
std::vector<std::uint8_t> demo_bytecode();
} // namespace regml
