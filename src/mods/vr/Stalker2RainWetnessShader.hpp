#pragma once

// Stalker 2 (UE5.5.4, SM6 DXIL): builds the right-eye version of a FRainWetnessCS shader in memory.
//
// The shader addresses the GBuffer with the raw dispatch thread id and only compares it with
// ViewportSize (cb0[5].zw), so it can never reach the second eye of a double-wide target. Every use of
// the viewport WIDTH is one of three integer compares:
//   id.x >= width            -> early out
//   id.x <  width - 1        -> right neighbour exists
//   tileCoord.x >= width     -> tile texel is outside the view (signed)
// Inverting exactly those compares makes the shader process x >= width instead of x < width. Dispatched
// over the full double-wide width with width = right ViewRect.Min.x it writes the right eye only, with
// real pixel coordinates (which is what the right view's SvPositionToTranslatedWorld expects).
//
// A compare predicate is a VBR6 field in the LLVM bitcode and the inverted value has the same encoded
// length, so this is an in-place edit plus the container checksum. Anything unexpected in the bitcode
// makes build_right_eye_shader fail; nothing is guessed.
//
// No engine, UEVR or Windows dependency: the file is also compiled by an offline test.

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace stalker2_rain_wetness_shader {
// The DXBC container checksum (MD5 rounds with DXBC's own padding) over everything after the digest.
inline std::array<uint8_t, 16> container_checksum(const uint8_t* container, size_t size) {
    static constexpr uint32_t k[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static constexpr uint8_t s[16] = {7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21};

    uint32_t state[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};

    const auto transform = [&state](const uint8_t* block) {
        uint32_t m[16];
        std::memcpy(m, block, sizeof(m));
        uint32_t a = state[0], b = state[1], c = state[2], d = state[3];

        for (uint32_t i = 0; i < 64; ++i) {
            uint32_t f = 0, g = 0;
            switch (i / 16) {
            case 0: f = (b & c) | (~b & d); g = i; break;
            case 1: f = (d & b) | (~d & c); g = (5 * i + 1) & 15; break;
            case 2: f = b ^ c ^ d; g = (3 * i + 5) & 15; break;
            default: f = c ^ (b | ~d); g = (7 * i) & 15; break;
            }
            const uint32_t t = a + f + k[i] + m[g];
            const uint32_t r = s[(i / 16) * 4 + (i & 3)];
            a = d;
            d = c;
            c = b;
            b += (t << r) | (t >> (32 - r));
        }

        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
    };

    constexpr size_t hashed_offset = 20;
    const auto* data = container + hashed_offset;
    const auto length = size - hashed_offset;
    const auto bits = static_cast<uint32_t>(length * 8);
    const auto bits_tail = static_cast<uint32_t>((length * 2) | 1);
    const auto full = length / 64;
    const auto rest = length % 64;

    for (size_t i = 0; i < full; ++i) {
        transform(data + i * 64);
    }

    uint8_t block[64]{};
    if (rest >= 56) {
        std::memcpy(block, data + full * 64, rest);
        block[rest] = 0x80;
        transform(block);
        std::memset(block, 0, sizeof(block));
        std::memcpy(block, &bits, 4);
    } else {
        std::memcpy(block, &bits, 4);
        std::memcpy(block + 4, data + full * 64, rest);
        block[4 + rest] = 0x80;
    }
    std::memcpy(block + 60, &bits_tail, 4);
    transform(block);

    std::array<uint8_t, 16> digest{};
    std::memcpy(digest.data(), state, digest.size());
    return digest;
}

namespace detail {
struct Failure {
    const char* reason;
};

struct AbbrevOp {
    enum Kind : uint8_t { Literal, Fixed, Vbr, Array, Char6, Blob } kind;
    uint64_t value;
};
using Abbrev = std::vector<AbbrevOp>;

struct Record {
    uint32_t code{};
    bool unabbreviated{};
    std::vector<uint64_t> ops{};
    std::vector<size_t> op_bits{}; // absolute bit position of every operand (unabbreviated records only)
};

class BitReader {
public:
    BitReader(const uint8_t* data, size_t size)
        : m_data{data}, m_bits{size * 8} {}

    uint64_t read(uint32_t width) {
        if (width > 64 || m_pos + width > m_bits) {
            throw Failure{"bitcode is truncated"};
        }
        uint64_t value = 0;
        for (uint32_t i = 0; i < width; ++i, ++m_pos) {
            value |= static_cast<uint64_t>((m_data[m_pos >> 3] >> (m_pos & 7)) & 1) << i;
        }
        return value;
    }

    uint64_t read_vbr(uint32_t width) {
        if (width < 2 || width > 32) {
            throw Failure{"bad VBR width"};
        }
        const uint64_t high = 1ull << (width - 1);
        uint64_t value = 0;
        for (uint32_t shift = 0; shift < 64; shift += width - 1) {
            const auto chunk = read(width);
            value |= (chunk & (high - 1)) << shift;
            if ((chunk & high) == 0) {
                return value;
            }
        }
        throw Failure{"VBR value is too long"};
    }

    void align32() { m_pos = (m_pos + 31) & ~size_t{31}; }
    void seek(size_t bit) {
        if (bit > m_bits) {
            throw Failure{"bitcode block leaves the module"};
        }
        m_pos = bit;
    }
    size_t position() const { return m_pos; }
    size_t size() const { return m_bits; }

private:
    const uint8_t* m_data;
    size_t m_bits;
    size_t m_pos{};
};

// Walks the module far enough to number the values of the (single) shader function and to follow the
// viewport width from its cbuffer load to every use.
class WidthCompareFinder {
public:
    struct Edit {
        size_t bit;          // position of the predicate operand (12 bits: two VBR6 chunks)
        uint32_t predicate;  // the inverted predicate
    };

    WidthCompareFinder(const uint8_t* bitcode, size_t size, int64_t axis = 0)
        : m_reader{bitcode, size}, m_axis{axis} {}

    std::vector<Edit> run() {
        if (m_reader.read(32) != 0xdec04342) { // 'B' 'C' 0xC0 0xDE
            throw Failure{"not LLVM bitcode"};
        }
        if (m_reader.read(2) != abbrev_enter_block || m_reader.read_vbr(8) != block_module) {
            throw Failure{"no LLVM module block"};
        }
        enter_block(block_module);

        if (m_functions_parsed != 1) {
            throw Failure{"expected exactly one shader function"};
        }
        if (m_early_outs != 1) {
            throw Failure{"expected exactly one width early-out"};
        }
        return m_edits;
    }

private:
    static constexpr uint32_t abbrev_end_block = 0;
    static constexpr uint32_t abbrev_enter_block = 1;
    static constexpr uint32_t abbrev_define = 2;
    static constexpr uint32_t abbrev_none = 3;

    static constexpr uint32_t block_info = 0;
    static constexpr uint32_t block_module = 8;
    static constexpr uint32_t block_constants = 11;
    static constexpr uint32_t block_function = 12;
    static constexpr uint32_t block_types = 17;

    static constexpr uint32_t dxil_cbuffer_load_legacy = 59;
    static constexpr uint32_t dxil_thread_id = 93;
    static constexpr uint32_t viewport_size_row = 5; // cb0[5].zw

    static constexpr uint32_t icmp_uge = 35;
    static constexpr uint32_t icmp_ult = 36;
    static constexpr uint32_t icmp_sge = 39;
    static constexpr uint32_t icmp_slt = 40;

    enum class Tag : uint8_t { None, ThreadX, ViewportRow, Width, WidthMinusOne };

    struct Type {
        enum Kind : uint8_t { Other, Void, Integer, Pointer, Function } kind{Other};
        std::vector<uint64_t> ops{};
    };

    struct Value {
        Tag tag{Tag::None};
        bool is_constant{};
        int64_t constant{};
    };

    BitReader m_reader;
    std::unordered_map<uint32_t, std::vector<Abbrev>> m_block_abbrevs{};
    std::vector<Type> m_types{};
    std::vector<Value> m_values{};
    std::vector<uint32_t> m_body_types{};
    std::vector<Edit> m_edits{};
    size_t m_functions_parsed{};
    int64_t m_axis{}; // 0: the width against id.x, 1: the height against id.y. "Width" below stands for either.
    size_t m_early_outs{};
    uint32_t m_constant_type{};

    Abbrev read_abbrev() {
        Abbrev abbrev{};
        const auto count = m_reader.read_vbr(5);
        for (uint64_t i = 0; i < count; ++i) {
            if (m_reader.read(1) != 0) {
                abbrev.push_back({AbbrevOp::Literal, m_reader.read_vbr(8)});
                continue;
            }
            switch (m_reader.read(3)) {
            case 1: abbrev.push_back({AbbrevOp::Fixed, m_reader.read_vbr(5)}); break;
            case 2: abbrev.push_back({AbbrevOp::Vbr, m_reader.read_vbr(5)}); break;
            case 3: abbrev.push_back({AbbrevOp::Array, 0}); break;
            case 4: abbrev.push_back({AbbrevOp::Char6, 0}); break;
            case 5: abbrev.push_back({AbbrevOp::Blob, 0}); break;
            default: throw Failure{"unknown abbreviation encoding"};
            }
        }
        return abbrev;
    }

    uint64_t read_scalar(const AbbrevOp& op) {
        switch (op.kind) {
        case AbbrevOp::Literal: return op.value;
        case AbbrevOp::Fixed: return op.value == 0 ? 0 : m_reader.read(static_cast<uint32_t>(op.value));
        case AbbrevOp::Vbr: return op.value == 0 ? 0 : m_reader.read_vbr(static_cast<uint32_t>(op.value));
        case AbbrevOp::Char6: return m_reader.read(6);
        default: throw Failure{"unexpected abbreviation operand"};
        }
    }

    Record read_record(uint32_t abbrev_id, const std::vector<Abbrev>& abbrevs) {
        Record record{};
        if (abbrev_id == abbrev_none) {
            record.unabbreviated = true;
            record.code = static_cast<uint32_t>(m_reader.read_vbr(6));
            const auto count = m_reader.read_vbr(6);
            for (uint64_t i = 0; i < count; ++i) {
                record.op_bits.push_back(m_reader.position());
                record.ops.push_back(m_reader.read_vbr(6));
            }
            return record;
        }

        const auto index = abbrev_id - 4;
        if (index >= abbrevs.size()) {
            throw Failure{"undefined abbreviation"};
        }

        std::vector<uint64_t> all{};
        const auto& abbrev = abbrevs[index];
        for (size_t i = 0; i < abbrev.size(); ++i) {
            if (abbrev[i].kind == AbbrevOp::Array) {
                if (i + 1 >= abbrev.size()) {
                    throw Failure{"array abbreviation has no element type"};
                }
                const auto count = m_reader.read_vbr(6);
                for (uint64_t j = 0; j < count; ++j) {
                    all.push_back(read_scalar(abbrev[i + 1]));
                }
                break;
            }
            if (abbrev[i].kind == AbbrevOp::Blob) {
                const auto count = m_reader.read_vbr(6);
                m_reader.align32();
                m_reader.seek(m_reader.position() + count * 8);
                m_reader.align32();
                break;
            }
            all.push_back(read_scalar(abbrev[i]));
        }

        if (all.empty()) {
            throw Failure{"empty abbreviated record"};
        }
        record.code = static_cast<uint32_t>(all.front());
        record.ops.assign(all.begin() + 1, all.end());
        return record;
    }

    static bool should_enter(uint32_t parent, uint32_t block) {
        if (parent == block_module) {
            return block == block_info || block == block_types || block == block_constants || block == block_function;
        }
        return parent == block_function && block == block_constants;
    }

    // Positioned right after the block id.
    void enter_block(uint32_t block) {
        const auto width = static_cast<uint32_t>(m_reader.read_vbr(4));
        m_reader.align32();
        const auto words = m_reader.read(32);
        const auto end = m_reader.position() + words * 32;
        if (end > m_reader.size()) {
            throw Failure{"bitcode block leaves the module"};
        }

        auto abbrevs = m_block_abbrevs[block];
        std::optional<uint32_t> info_target{};
        const auto module_value_count = m_values.size();

        if (block == block_function) {
            begin_function();
        }

        while (true) {
            const auto id = static_cast<uint32_t>(m_reader.read(width));
            if (id == abbrev_end_block) {
                m_reader.align32();
                break;
            }
            if (id == abbrev_enter_block) {
                const auto child = static_cast<uint32_t>(m_reader.read_vbr(8));
                if (should_enter(block, child)) {
                    enter_block(child);
                } else {
                    m_reader.read_vbr(4);
                    m_reader.align32();
                    const auto child_words = m_reader.read(32);
                    m_reader.seek(m_reader.position() + child_words * 32);
                }
                continue;
            }
            if (id == abbrev_define) {
                auto abbrev = read_abbrev();
                if (block == block_info) {
                    if (!info_target) {
                        throw Failure{"abbreviation without a target block"};
                    }
                    m_block_abbrevs[*info_target].push_back(std::move(abbrev));
                } else {
                    abbrevs.push_back(std::move(abbrev));
                }
                continue;
            }

            const auto record = read_record(id, abbrevs);
            switch (block) {
            case block_info:
                if (record.code == 1 && !record.ops.empty()) {
                    info_target = static_cast<uint32_t>(record.ops[0]);
                }
                break;
            case block_module: on_module_record(record); break;
            case block_types: on_type_record(record); break;
            case block_constants: on_constant_record(record); break;
            case block_function: on_instruction(record); break;
            default: break;
            }
        }

        if (m_reader.position() != end) {
            throw Failure{"bitcode block size mismatch"};
        }
        if (block == block_function) {
            m_values.resize(module_value_count);
        }
    }

    void on_type_record(const Record& record) {
        Type type{};
        switch (record.code) {
        case 1:  // NUMENTRY
        case 19: // STRUCT_NAME
            return;
        case 2: type.kind = Type::Void; break;
        case 7: type.kind = Type::Integer; break;
        case 8: type.kind = Type::Pointer; break;
        case 21: type.kind = Type::Function; break;
        default: break;
        }
        type.ops = record.ops;
        m_types.push_back(std::move(type));
    }

    const Type& type_at(uint64_t index) const {
        if (index >= m_types.size()) {
            throw Failure{"type index out of range"};
        }
        return m_types[static_cast<size_t>(index)];
    }

    void on_module_record(const Record& record) {
        constexpr uint32_t code_global_variable = 7, code_function = 8, code_alias_old = 9, code_alias = 14;
        if (record.code == code_function) {
            if (record.ops.size() < 3) {
                throw Failure{"short function record"};
            }
            m_values.push_back({});
            if (record.ops[2] == 0) { // has a body
                auto type = static_cast<uint32_t>(record.ops[0]);
                if (type_at(type).kind == Type::Pointer) {
                    type = static_cast<uint32_t>(type_at(type).ops.at(0));
                }
                m_body_types.push_back(type);
            }
        } else if (record.code == code_global_variable || record.code == code_alias_old || record.code == code_alias) {
            m_values.push_back({});
        }
    }

    void on_constant_record(const Record& record) {
        constexpr uint32_t code_set_type = 1, code_null = 2, code_integer = 4;
        if (record.code == code_set_type) {
            m_constant_type = static_cast<uint32_t>(record.ops.at(0));
            return;
        }
        Value value{};
        if (type_at(m_constant_type).kind == Type::Integer) {
            if (record.code == code_null) {
                value.is_constant = true;
            } else if (record.code == code_integer) {
                const auto raw = record.ops.at(0);
                value.is_constant = true;
                value.constant = (raw & 1) != 0 ? -static_cast<int64_t>(raw >> 1) : static_cast<int64_t>(raw >> 1);
            }
        }
        m_values.push_back(value);
    }

    void begin_function() {
        if (m_functions_parsed >= m_body_types.size()) {
            throw Failure{"function body without a declaration"};
        }
        const auto& type = type_at(m_body_types[m_functions_parsed++]);
        if (type.kind != Type::Function || type.ops.size() < 2) {
            throw Failure{"bad shader function type"};
        }
        m_values.resize(m_values.size() + type.ops.size() - 2); // [vararg, return type, parameters...]
    }

    // Operands are encoded relative to the next value number; a forward reference is followed by its type.
    size_t value_index(uint64_t relative) const {
        return static_cast<uint32_t>(static_cast<uint32_t>(m_values.size()) - static_cast<uint32_t>(relative));
    }
    size_t take_typed(const Record& record, size_t& slot) const {
        const auto index = value_index(record.ops.at(slot++));
        if (index >= m_values.size()) {
            ++slot;
        }
        return index;
    }
    Tag tag_of(size_t index) const { return index < m_values.size() ? m_values[index].tag : Tag::None; }
    bool is_width(size_t index) const { return tag_of(index) == Tag::Width || tag_of(index) == Tag::WidthMinusOne; }
    bool is_constant(size_t index, int64_t value) const {
        return index < m_values.size() && m_values[index].is_constant && m_values[index].constant == value;
    }
    void reject_width(size_t index) const {
        if (is_width(index)) {
            throw Failure{"the viewport width has an unknown use"};
        }
    }
    void define(Tag tag = Tag::None) { m_values.push_back({tag, false, 0}); }

    void on_instruction(const Record& record) {
        constexpr uint32_t code_declare_blocks = 1, code_binop = 2, code_cast = 3, code_ret = 10, code_br = 11,
                           code_switch = 12, code_unreachable = 15, code_phi = 16, code_extract_value = 26,
                           code_cmp2 = 28, code_vselect = 29, code_debug_loc_again = 33, code_call = 34,
                           code_debug_loc = 35, code_fence = 36, code_gep = 43, code_store = 44,
                           code_store_atomic = 45;
        size_t slot = 0;

        switch (record.code) {
        case code_declare_blocks:
        case code_ret:
        case code_br:
        case code_unreachable:
        case code_debug_loc_again:
        case code_debug_loc:
        case code_fence:
            return;
        case code_switch:
            reject_width(value_index(record.ops.at(1)));
            return;
        case code_store:
        case code_store_atomic:
            reject_width(take_typed(record, slot));
            reject_width(take_typed(record, slot));
            return;
        case code_binop: {
            const auto left = take_typed(record, slot);
            const auto right = value_index(record.ops.at(slot++));
            constexpr uint64_t opcode_add = 0;
            if (tag_of(left) == Tag::Width && is_constant(right, -1) && record.ops.at(slot) == opcode_add) {
                define(Tag::WidthMinusOne);
                return;
            }
            reject_width(left);
            reject_width(right);
            define();
            return;
        }
        case code_cast:
            reject_width(take_typed(record, slot));
            define();
            return;
        case code_phi: // [type, (signed relative value, block)*]
            for (size_t i = 1; i + 1 < record.ops.size(); i += 2) {
                const auto raw = record.ops[i];
                const auto delta = (raw & 1) != 0 ? -static_cast<int64_t>(raw >> 1) : static_cast<int64_t>(raw >> 1);
                reject_width(static_cast<size_t>(static_cast<int64_t>(m_values.size()) - delta));
            }
            define();
            return;
        case code_vselect: {
            reject_width(take_typed(record, slot));
            reject_width(value_index(record.ops.at(slot++)));
            define();
            return;
        }
        case code_gep: // [inbounds, type, (typed value)*]
            for (slot = 2; slot < record.ops.size();) {
                reject_width(take_typed(record, slot));
            }
            define();
            return;
        case code_extract_value: {
            const auto aggregate = take_typed(record, slot);
            if (tag_of(aggregate) == Tag::ViewportRow) {
                const auto component = record.ops.at(slot);
                if (component != 2 && component != 3) {
                    throw Failure{"unknown component next to the viewport size"};
                }
                define(component == uint64_t(2 + m_axis) ? Tag::Width : Tag::None);
                return;
            }
            define();
            return;
        }
        case code_cmp2: {
            const auto left = take_typed(record, slot);
            const auto right = value_index(record.ops.at(slot++));
            on_compare(record, slot, left, right);
            define();
            return;
        }
        case code_call:
            on_call(record);
            return;
        default:
            define(); // every remaining instruction in SM6 shaders (load, alloca, atomicrmw, ...) defines a value
            return;
        }
    }

    void on_compare(const Record& record, size_t predicate_slot, size_t left, size_t right) {
        reject_width(left);
        if (!is_width(right)) {
            return;
        }

        const auto predicate = record.ops.at(predicate_slot);
        uint32_t inverted = 0;
        if (predicate == icmp_uge && tag_of(right) == Tag::Width && tag_of(left) == Tag::ThreadX) {
            inverted = icmp_ult;
            ++m_early_outs;
        } else if (predicate == icmp_ult && tag_of(right) == Tag::WidthMinusOne) {
            inverted = icmp_uge;
        } else if (predicate == icmp_sge && tag_of(right) == Tag::Width) {
            inverted = icmp_slt;
        } else {
            throw Failure{"the viewport width has an unknown compare"};
        }

        if (!record.unabbreviated) {
            throw Failure{"abbreviated compare"};
        }
        m_edits.push_back({record.op_bits.at(predicate_slot), inverted});
    }

    void on_call(const Record& record) {
        // [attributes, calling convention (bit 15: explicit type), function type, callee, arguments...]
        if (record.ops.size() < 4 || ((record.ops[1] >> 15) & 1) == 0) {
            throw Failure{"unknown call encoding"};
        }
        const auto& type = type_at(record.ops[2]);
        if (type.kind != Type::Function || type.ops.size() < 2) {
            throw Failure{"bad callee type"};
        }

        size_t slot = 3;
        take_typed(record, slot);
        std::vector<size_t> args{};
        for (; slot < record.ops.size(); ++slot) {
            args.push_back(value_index(record.ops[slot]));
            reject_width(args.back());
        }

        if (type_at(type.ops[1]).kind == Type::Void) {
            return;
        }

        if (args.size() == 2 && is_constant(args[0], dxil_thread_id) && is_constant(args[1], m_axis)) {
            define(Tag::ThreadX);
        } else if (args.size() == 3 && is_constant(args[0], dxil_cbuffer_load_legacy) &&
                   is_constant(args[2], viewport_size_row) && returns_integers(type)) {
            define(Tag::ViewportRow);
        } else {
            define();
        }
    }

    // %dx.types.CBufRet.i32 = { i32, i32, i32, i32 } (the float overload of the same row is something else)
    bool returns_integers(const Type& function) const {
        const auto& result = type_at(function.ops[1]);
        return result.kind == Type::Other && result.ops.size() == 5 && type_at(result.ops[1]).kind == Type::Integer;
    }
};
} // namespace detail

// Returns the right-eye container (same size, valid checksum), or nullopt and a reason.
// `from_x`, `from_y`: which axes start at the viewport size instead of ending there. The height is needed for a view that lies
// below another one in the target (the sharp views of quad views).
inline std::optional<std::vector<uint8_t>> build_right_eye_shader(const uint8_t* container, size_t size, std::string& error, bool from_x = true, bool from_y = false) {
    const auto read32 = [container](size_t offset) {
        uint32_t value = 0;
        std::memcpy(&value, container + offset, sizeof(value));
        return value;
    };

    if (container == nullptr || size < 64 || read32(0) != 0x43425844 /* DXBC */ || read32(24) != size) {
        error = "not a DXBC container";
        return std::nullopt;
    }

    const auto original_digest = container_checksum(container, size);
    if (std::memcmp(original_digest.data(), container + 4, original_digest.size()) != 0) {
        error = "the original checksum does not match";
        return std::nullopt;
    }

    const auto part_count = read32(28);
    if (part_count == 0 || part_count > 64 || 32 + part_count * 4ull > size) {
        error = "bad container part table";
        return std::nullopt;
    }

    for (uint32_t i = 0; i < part_count; ++i) {
        const size_t part = read32(32 + i * 4);
        if (part + 8 > size || read32(part) != 0x4C495844 /* DXIL */) {
            continue;
        }

        // part header (8) + { program version, size in dwords, 'DXIL', DXIL version, bitcode offset, bitcode size }
        const auto program = part + 8;
        if (program + 24 > size || read32(program + 8) != 0x4C495844) {
            error = "bad DXIL program header";
            return std::nullopt;
        }
        const auto bitcode = program + 8 + read32(program + 16);
        const size_t bitcode_size = read32(program + 20);
        if (bitcode > size || bitcode_size > size - bitcode) {
            error = "DXIL bitcode leaves the container";
            return std::nullopt;
        }

        try {
            std::vector<detail::WidthCompareFinder::Edit> edits{};
            for (const int64_t axis : {0, 1}) {
                if (axis == 0 ? from_x : from_y) {
                    detail::WidthCompareFinder finder{container + bitcode, bitcode_size, axis};
                    const auto found = finder.run();
                    edits.insert(edits.end(), found.begin(), found.end());
                }
            }
            std::vector<uint8_t> result{container, container + size};

            for (const auto& edit : edits) {
                const uint32_t encoded = (edit.predicate & 31) | 32 | ((edit.predicate >> 5) << 6);
                for (size_t bit = 0; bit < 12; ++bit) {
                    const auto position = edit.bit + bit;
                    auto& byte = result[bitcode + (position >> 3)];
                    const auto mask = static_cast<uint8_t>(1u << (position & 7));
                    byte = static_cast<uint8_t>(((encoded >> bit) & 1) != 0 ? (byte | mask) : (byte & ~mask));
                }
            }

            const auto digest = container_checksum(result.data(), result.size());
            std::memcpy(result.data() + 4, digest.data(), digest.size());
            return result;
        } catch (const detail::Failure& failure) {
            error = failure.reason;
        } catch (const std::exception& e) {
            error = e.what();
        }
        return std::nullopt;
    }

    error = "no DXIL part";
    return std::nullopt;
}
} // namespace stalker2_rain_wetness_shader
