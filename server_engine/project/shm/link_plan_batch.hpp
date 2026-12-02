#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <span>
#include <stdexcept>
#include <unordered_set>

namespace runtime_link_batch01 {
// Experiment bounds allocation; never silently fall back to another mode.
inline std::size_t checked_slots(std::size_t count, std::size_t multiplier,
                                 std::size_t entry_bytes) {
    constexpr std::size_t limit = 256u * 1024u * 1024u;
    if (!multiplier || !entry_bytes || count > limit / entry_bytes / multiplier)
        throw std::length_error("Runtime Link batch cache exceeds experimental limit");
    return count * multiplier;
}

template<class E, std::size_t N>
E& root_at(std::span<E> dense, std::array<E,N>& legacy,
           std::uint32_t raw, std::uint32_t slot) noexcept {
    // Exact WHO validation remains in caller, even on indexed path.
    if (slot && slot < dense.size()) return dense[slot];
    return legacy[raw & (N-1)];
}

template<class E, std::size_t N>
E& recipe_at(std::span<E> paths, std::span<E> links,
             std::array<E,N>& legacy, std::uint32_t type,
             std::uint32_t member, std::uint32_t path, bool target) noexcept {
    // A persisted Path WHERE is unique; source/target roles are different recipes.
    if (path && path <= paths.size()/2)
        return paths[(std::size_t(path)-1)*2 + std::size_t(target)];
    const auto key = (std::uint64_t{type} * 0x9e3779b185ebca87ull) ^
        (std::uint64_t{member} * 0xc2b2ae3d27d4eb4full) ^ std::uint64_t{target};
    const auto hash = key ^ (key >> 32);
    return !links.empty() ? links[hash & (links.size()-1)] : legacy[hash & (N-1)];
}

struct census {
    std::uint64_t calls=0, source=0, target=0, path_calls=0, root_hits=0,
        recipe_hits=0, conflicts=0, path_conflicts=0, deref_hits=0, deref_words=0, path_hits=0;
    std::array<std::uint64_t,2> unique_paths{};
    std::array<std::unordered_set<std::uint64_t>,2> keys;
    std::unordered_set<std::uint32_t> roots;
    // No timers, no logging inside loop. Only enabled in separate census runs.
    void observe(std::uint32_t who, std::uint32_t type, std::uint32_t member,
                 bool is_path, bool is_target, bool root_hit, bool hit,
                 bool occupied, std::uint32_t dereferences) {
        ++calls;
        is_target ? ++target : ++source;
        path_calls += is_path;
        root_hits += root_hit;
        recipe_hits += hit;
        path_hits += is_path && hit;
        conflicts += !hit && occupied;
        path_conflicts += is_path && !hit && occupied;
        deref_hits += hit && dereferences != 0;
        if (hit) deref_words += dereferences;
        roots.insert(who);
        if (keys[is_target].insert((std::uint64_t{type}<<32)|member).second && is_path)
            ++unique_paths[is_target];
    }
    void report() const noexcept {
        using U=unsigned long long;
        std::fprintf(stderr,"CW_LINK_CENSUS calls=%llu source=%llu target=%llu paths=%llu root_hits=%llu recipe_hits=%llu conflicts=%llu path_conflicts=%llu deref_hits=%llu deref_words=%llu unique_roots=%llu unique_source=%llu unique_target=%llu path_hits=%llu unique_source_paths=%llu unique_target_paths=%llu\n",
            U(calls),U(source),U(target),U(path_calls),U(root_hits),U(recipe_hits),U(conflicts),U(path_conflicts),U(deref_hits),U(deref_words),U(roots.size()),U(keys[0].size()),U(keys[1].size()),U(path_hits),U(unique_paths[0]),U(unique_paths[1]));
    }
};
inline void config(std::size_t roots, std::size_t paths, std::size_t legacy,
                   std::size_t root_bytes, std::size_t recipe_bytes, bool collect) noexcept {
    using U=unsigned long long;
    std::fprintf(stderr,"CW_LINK_BATCH roots=%llu paths=%llu legacy=%llu root_entry=%llu recipe_entry=%llu bytes=%llu census=%d\n",
        U(roots),U(paths),U(legacy),U(root_bytes),U(recipe_bytes),U(roots*root_bytes+(paths+legacy)*recipe_bytes),int(collect));
}
}
