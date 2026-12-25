#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

namespace uevr::rhi_command_list {

inline constexpr size_t max_root_offset = 0x48;
inline constexpr size_t command_next_offset = sizeof(uintptr_t);

// UE5 command lists keep { Root, CommandLink } side by side. CommandLink is the address of the last command's
// Next field (null), or of Root itself while the list is empty. UE5.5 moved the pair behind an FMemStackBase
// (0 -> 0x28), whose allocation cursor at +0 can look like a command because freed commands leave their vtables
// behind. Checking both ends tells the real list apart from such leftovers.
// Returns the offset of Root, or nothing while the list is empty or unproven (try again on the next frame).
template<class Read, class ValidCommand>
std::optional<size_t> find_root_offset(uintptr_t list, Read&& read, ValidCommand&& valid_command) {
    for (size_t offset = 0; offset <= max_root_offset; offset += sizeof(uintptr_t)) {
        uintptr_t root{}, link{}, first_next{}, last_next{};
        if (!read(list + offset, root) || !read(list + offset + sizeof(uintptr_t), link)) {
            return std::nullopt;
        }
        constexpr uintptr_t alignment_mask = sizeof(uintptr_t) - 1;
        if (root == 0 || link <= command_next_offset || (root & alignment_mask) != 0 || (link & alignment_mask) != 0) {
            continue;
        }
        const auto last = link - command_next_offset;
        if (!read(link, last_next) || last_next != 0 || !read(root + command_next_offset, first_next) ||
            (first_next == 0) != (last == root) || !valid_command(root) || (last != root && !valid_command(last))) {
            continue;
        }
        return offset;
    }
    return std::nullopt;
}

// UE5.6 hands RenderTexture_RenderThread its FRDGBuilder instead of the command list. The builder keeps the list here.
inline constexpr size_t builder_list_offset = 0xc0;

enum class Argument { unknown, list, builder };

// What a callback's argument is, or unknown while the list is empty or unproven (try again on the next frame).
template<class Read, class ValidCommand>
Argument classify_argument(uintptr_t argument, Read&& read, ValidCommand&& valid_command) {
    if (argument == 0 || argument % sizeof(uintptr_t) != 0) {
        return Argument::unknown;
    }
    if (find_root_offset(argument, read, valid_command)) {
        return Argument::list;
    }
    uintptr_t list{};
    if (!read(argument + builder_list_offset, list) || list == 0 || list == argument || list % sizeof(uintptr_t) != 0) {
        return Argument::unknown;
    }
    return find_root_offset(list, read, valid_command) ? Argument::builder : Argument::unknown;
}

}
