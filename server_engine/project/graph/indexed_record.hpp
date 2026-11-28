#pragma once

#include "graph.hpp"

#include <array>

namespace cw::server {

struct indexed_record_path final {
    std::array<std::size_t, 64> base_slots;
    std::size_t depth = 0;
    type_handle owner{};
};

// Slots are absolute indices in the base table. A rule on the current record
// hides inherited rules. Two paths are ambiguous even if their owners match.
template<class ReadRecord, class ReadBase>
bool find_indexed_record(type_handle root, const ReadRecord& read_record,
    const ReadBase& read_base, indexed_record_path& result) noexcept {
    result.owner = {};
    result.depth = 0;
    std::array<std::size_t, 64> path;
    const auto walk = [&](const auto& self, type_handle record, std::size_t depth) noexcept -> bool {
        type_entry value;
        if (!read_record(record, value) || value.kind != graph_type_kind::record)
            return false;
        if (value.index_member_slot()) {
            if (result.owner) return false;
            result.owner = record;
            result.depth = depth;
            for (std::size_t i = 0; i < depth; ++i) result.base_slots[i] = path[i];
            return true;
        }
        if (depth == path.size()) return value.bases.count == 0;
        for (std::size_t i = 0; i < value.bases.count; ++i) {
            const auto slot = static_cast<std::size_t>(value.bases.begin) + i;
            const auto base = read_base(record, i, slot);
            if (!base) return false;
            path[depth] = slot;
            if (!self(self, base, depth + 1)) return false;
        }
        return true;
    };
    return walk(walk, root, 0) && result.owner;
}

} // namespace cw::server
