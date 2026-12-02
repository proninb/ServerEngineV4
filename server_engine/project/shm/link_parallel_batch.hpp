#pragma once
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>

namespace runtime_link_parallel02 {
// Stable, contiguous ranges; multiplication by n cannot overflow size_t.
inline std::pair<std::size_t,std::size_t> range(std::size_t n, std::size_t lanes, std::size_t lane) noexcept {
    const auto q = n / lanes, r = n % lanes;
    const auto first = q * lane + (lane < r ? lane : r);
    return {first, first + q + (lane < r ? 1u : 0u)};
}
inline constexpr std::uint32_t program_flag = 1u << 30;
inline constexpr std::uint32_t payload_mask = program_flag - 1u;
// Packed direct offsets and the two flag bits must never change.
inline bool rebase_word(std::uint32_t& word, std::size_t local_programs, std::size_t prefix) noexcept {
    if (!(word & program_flag)) return true;
    const auto local = word & payload_mask;
    if (!local || local > local_programs || prefix > payload_mask - local) return false;
    word = (word & ~payload_mask) | static_cast<std::uint32_t>(prefix + local);
    return true;
}
// Order of per-range physical programs and dereference words is their original
// Link WHERE order, source before target. No deduplication or renumbering of links.
template<class Program>
inline bool rebase_program(Program& program, std::size_t local_words, std::size_t prefix) noexcept {
    const auto begin = std::size_t(program.dereference_begin), count = std::size_t(program.dereference_count);
    constexpr auto limit = (std::numeric_limits<std::uint32_t>::max)();
    if (!count || begin > local_words || count > local_words - begin ||
        prefix > limit || local_words > limit - prefix) return false;
    program.dereference_begin = static_cast<std::uint32_t>(prefix + begin);
    return true;
}
inline std::size_t recipe_slots(std::size_t lanes) noexcept {
    // Max total heap recipe entries: 1,048,576 (48 MiB with current records).
    return lanes == 8 ? 131072u : 262144u;
}
}
