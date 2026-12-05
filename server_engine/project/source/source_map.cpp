#include "../construction/publish_source_profile.hpp"
#include "source_map.hpp"
#include <cstdio>
#include "../graph/native_link_store.hpp"
#include <type_traits>

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace cw::server {
namespace {

constexpr auto max_index =
    (std::numeric_limits<std::uint32_t>::max)();

[[nodiscard]] bool is_type(
    source_data_ref data) noexcept {

    return data.kind() ==
            source_data_kind::type_declaration ||
        data.kind() ==
            source_data_kind::type_definition;
}

[[nodiscard]] std::uint64_t key(
    file_id file,
    std::uint32_t data) noexcept {

    return
        (std::uint64_t{file.value()} << 32) |
        data;
}

}

server_status source_map_delta::reset() noexcept {

    try {
        root_records.clear();
        contributions.clear();
        dependencies.clear();
        initialization_targets.clear();

        root_seen.clear();
        root_seen_generation = 0;
        root_dependency_seen.clear();
        root_initialization_seen.clear();
        completed_roots.clear();

        active_root = {};
        active_contribution_begin = 0;
        active_dependency_begin = 0;
        active_initialization_begin = 0;

        return server_status::success;
    }
    catch (...) {
        return server_status::io_error;
    }
}

std::uint64_t source_map_delta::contribution_hash(
    std::uint64_t owner_key) noexcept {

    auto hash = owner_key;
    hash ^= hash >> 33;
    hash *= 0xff51afd7ed558ccdULL;
    hash ^= hash >> 33;
    hash *= 0xc4ceb9fe1a85ec53ULL;
    hash ^= hash >> 33;
    return hash;
}

std::size_t source_map_delta::contribution_position(
    std::uint64_t owner_key,
    std::uint64_t hash) const noexcept {

    const auto mask =
        root_seen.size() - 1;

    auto position =
        static_cast<std::size_t>(
            hash) &
        mask;

    while (
        root_seen[position].generation ==
            root_seen_generation &&
        root_seen[position].key !=
            owner_key) {

        position =
            (position + 1) &
            mask;
    }

    return position;
}

void source_map_delta::grow_contribution_index() {

    const auto count =
        contributions.size() -
        active_contribution_begin;

    if (!root_seen.empty() &&
        count <
            root_seen.size() / 2) {

        return;
    }

    if (root_seen.size() >
        root_seen.max_size() / 2) {

        throw std::length_error(
            "BUILD Source Map contribution index capacity exceeded");
    }

    std::vector<contribution_slot>
        previous(
            root_seen.empty()
            ? 16
            : root_seen.size() * 2);

    root_seen.swap(
        previous);

    for (const auto& slot :
         previous) {

        if (slot.generation ==
            root_seen_generation) {

            root_seen[
                contribution_position(
                    slot.key,
                    contribution_hash(
                        slot.key))] =
                slot;
        }
    }
}

void source_map_delta::begin_contribution_generation() noexcept {

    if (++root_seen_generation == 0) {
        for (auto& slot :
             root_seen) {

            slot = {};
        }

        root_seen_generation = 1;
    }
}

server_status source_map_delta::begin_root(
    file_id root) noexcept {

    if (!root ||
        active_root ||
        contributions.size() > max_index ||
        dependencies.size() > max_index ||
        initialization_targets.size() >
            max_index) {

        return server_status::
            project_configuration_invalid;
    }

    try {
        if (completed_roots.contains(
                root.value())) {

            return server_status::
                project_configuration_invalid;
        }

        begin_contribution_generation();
        root_dependency_seen.clear();
        root_initialization_seen.clear();

        active_root =
            root;

        active_contribution_begin =
            static_cast<std::uint32_t>(
                contributions.size());

        active_dependency_begin =
            static_cast<std::uint32_t>(
                dependencies.size());

        active_initialization_begin =
            static_cast<std::uint32_t>(
                initialization_targets.size());

        return server_status::success;
    }
    catch (...) {
        return server_status::io_error;
    }
}

server_status source_map_delta::add(
    file_id file,
    source_data_ref data) noexcept {

    if (!active_root ||
        !file ||
        !data) {

        return server_status::
            project_configuration_invalid;
    }

    try {
        const auto owner_key =
            key(
                file,
                is_type(data)
                    ? data.slot()
                    : data.raw());

        const auto owner_hash =
            contribution_hash(
                owner_key);

        std::size_t owner_position = 0;

        if (!root_seen.empty()) {
            owner_position =
                contribution_position(
                    owner_key,
                    owner_hash);

            const auto& owner =
                root_seen[
                    owner_position];

            if (owner.generation ==
                root_seen_generation) {

                auto& existing =
                    contributions[
                        owner.position].data;

                if (is_type(data) &&
                    existing.kind() ==
                        source_data_kind::
                            type_declaration &&
                    data.kind() ==
                        source_data_kind::
                            type_definition) {

                    existing =
                        data;
                }

                return server_status::success;
            }
        }

        if (contributions.size() >=
            max_index) {

            return server_status::io_error;
        }

        const auto position =
            static_cast<std::uint32_t>(
                contributions.size());

        const auto previous_capacity =
            root_seen.size();

        grow_contribution_index();

        if (root_seen.size() !=
            previous_capacity) {

            owner_position =
                contribution_position(
                    owner_key,
                    owner_hash);
        }

        contributions.push_back({
            file,
            data,
        });

        root_seen[owner_position] = {
            owner_key,
            position,
            root_seen_generation,
        };

        return server_status::success;
    }
    catch (...) {
        return server_status::io_error;
    }
}

server_status source_map_delta::add_dependency(
    identity_ref identity) noexcept {

    if (!identity) {
        return server_status::
            project_configuration_invalid;
    }

    if (identity.kind() ==
        identity_kind::type) {

        return add_dependency(
            source_dependency_ref::type(
                identity));
    }

    if (identity.kind() ==
        identity_kind::object) {

        return add_dependency(
            source_dependency_ref::object(
                identity));
    }

    return server_status::
        project_configuration_invalid;
}

server_status source_map_delta::add_dependency(
    source_dependency_ref dependency) noexcept {

    if (!active_root ||
        !dependency) {

        return server_status::
            project_configuration_invalid;
    }

    try {
        const auto inserted =
            root_dependency_seen.insert(
                dependency.raw());

        if (!inserted.second) {
            return server_status::success;
        }

        if (dependencies.size() >=
            max_index) {

            root_dependency_seen.erase(
                dependency.raw());

            return server_status::io_error;
        }

        dependencies.push_back(
            dependency);

        return server_status::success;
    }
    catch (...) {
        return server_status::io_error;
    }
}

server_status source_map_delta::add_initialization(
    object_endpoint target) noexcept {

    if (!active_root ||
        !target.object ||
        !target.member) {

        return server_status::
            project_configuration_invalid;
    }

    const auto target_key =
        (static_cast<std::uint64_t>(
             target.object.value()) << 32) |
        target.member.value();

    try {
        const auto inserted =
            root_initialization_seen.insert(
                target_key);

        if (!inserted.second) {
            return server_status::success;
        }

        if (initialization_targets.size() >=
            max_index) {

            root_initialization_seen.erase(
                target_key);

            return server_status::io_error;
        }

        initialization_targets.push_back(
            target);

        return server_status::success;
    }
    catch (...) {
        return server_status::io_error;
    }
}

server_status source_map_delta::end_root() noexcept {

    if (!active_root) {
        return server_status::
            project_configuration_invalid;
    }

    const auto contribution_count =
        contributions.size() -
        active_contribution_begin;

    const auto dependency_count =
        dependencies.size() -
        active_dependency_begin;

    const auto initialization_count =
        initialization_targets.size() -
        active_initialization_begin;

    if (contribution_count > max_index ||
        dependency_count > max_index ||
        initialization_count > max_index) {

        return server_status::io_error;
    }

    try {
        const auto inserted =
            completed_roots.insert(
                active_root.value());

        if (!inserted.second) {
            return server_status::
                project_configuration_invalid;
        }

        try {
            root_records.push_back({
                active_root,
                {
                    active_contribution_begin,
                    static_cast<std::uint32_t>(
                        contribution_count),
                },
                {
                    active_dependency_begin,
                    static_cast<std::uint32_t>(
                        dependency_count),
                },
                {
                    active_initialization_begin,
                    static_cast<std::uint32_t>(
                        initialization_count),
                },
            });
        }
        catch (...) {
            completed_roots.erase(
                active_root.value());

            return server_status::io_error;
        }

        active_root = {};
        root_dependency_seen.clear();
        root_initialization_seen.clear();

        return server_status::success;
    }
    catch (...) {
        return server_status::io_error;
    }
}


server_status source_map::reset(
    std::size_t file_count) noexcept {

    if (file_count > max_index) {
        return server_status::io_error;
    }

    try {
        root_ranges.assign(
            file_count,
            {});

        root_dependency_ranges.assign(
            file_count,
            {});

        completed_roots.assign(
            file_count,
            false);

        file_ranges.assign(
            file_count,
            {});

        contributions.clear();
        file_indices.clear();

        dependencies.clear();
        dependency_index.clear();
        dependent_roots.clear();

        root_initialization_ranges.assign(
            file_count,
            {});

        initialization_targets.clear();

        type_presence.clear();
        object_presence.clear();
        link_presence.clear();

        root_seen.clear();
        root_seen_generation = 0;
        root_dependency_seen.clear();
        root_initialization_seen.clear();

        active_root = {};
        active_root_begin = 0;
        active_dependency_begin = 0;
        active_initialization_begin = 0;
        native_staging.reset();
        bulk_next_link = 0;
        finalized_value = false;

        return server_status::success;
    }
    catch (...) {
        return server_status::io_error;
    }
}

server_status source_map::begin_root(
    file_id root) noexcept {

    if (!root ||
        active_root ||
        finalized_value ||
        staged_size() > max_index ||
        dependencies.size() > max_index) {

        return server_status::
            project_configuration_invalid;
    }

    try {
        if (root.value() >
            root_ranges.size()) {

            root_ranges.resize(
                root.value());

            root_dependency_ranges.resize(
                root.value());

            root_initialization_ranges.resize(
                root.value());

            completed_roots.resize(
                root.value());
        }

        if (completed_roots[
                root.value() - 1]) {

            return server_status::
                project_configuration_invalid;
        }

        begin_contribution_generation();
        root_dependency_seen.clear();
        root_initialization_seen.clear();

        active_root = root;

        active_root_begin =
            static_cast<std::uint32_t>(
                staged_size());

        active_dependency_begin =
            static_cast<std::uint32_t>(
                dependencies.size());

        active_initialization_begin =
            static_cast<std::uint32_t>(
                initialization_targets.size());

        return server_status::success;
    }
    catch (...) {
        return server_status::io_error;
    }
}

void source_map::begin_contribution_generation() noexcept {
    // Starting a tiny root after a large one must not clear the large table.
    // Generation tags make root reset O(1); only uint32 wrap clears storage.
    if (++root_seen_generation == 0) {
        for (auto& slot : root_seen) {
            slot = {};
        }
        root_seen_generation = 1;
    }
}

std::uint64_t source_map::contribution_hash(
    std::uint64_t owner_key) noexcept {

    auto hash = owner_key;
    hash ^= hash >> 33;
    hash *= 0xff51afd7ed558ccdULL;
    hash ^= hash >> 33;
    hash *= 0xc4ceb9fe1a85ec53ULL;
    hash ^= hash >> 33;
    return hash;
}

std::size_t source_map::contribution_position(
    std::uint64_t owner_key,
    std::uint64_t hash) const noexcept {

    const auto mask = root_seen.size() - 1;
    auto position = static_cast<std::size_t>(hash) & mask;

    while (
        root_seen[position].generation == root_seen_generation &&
        root_seen[position].key != owner_key) {

        position = (position + 1) & mask;
    }

    return position;
}

void source_map::grow_contribution_index() {
    const auto count = contributions.size() - active_root_begin;
    if (!root_seen.empty() && count < root_seen.size() / 2) {
        return;
    }
    if (root_seen.size() > root_seen.max_size() / 2) {
        throw std::length_error("Source contribution index capacity exceeded");
    }
    std::vector<contribution_slot> previous(root_seen.empty() ? 16 : root_seen.size() * 2);
    root_seen.swap(previous);
    for (const auto& slot : previous) {
        if (slot.generation == root_seen_generation) {
            root_seen[
                contribution_position(
                    slot.key,
                    contribution_hash(
                        slot.key))] = slot;
        }
    }
}

// Staging-only map. All handles must be newly created, consecutive, and
// emitted exactly once, across roots. Normal deduplication is not applicable.
server_status source_map::begin_new_link_staging(std::size_t before, bool native) noexcept {
    if (bulk_next_link || active_root || finalized_value ||
        !root_ranges.empty() || !file_ranges.empty() || !contributions.empty() ||
        !dependencies.empty() || !initialization_targets.empty() || !root_seen.empty() ||
        before > source_data_ref::slot_mask)
        return server_status::project_configuration_invalid;
    if (native) {
        try { native_staging.begin(); } catch (...) { return server_status::io_error; }
    }
    bulk_next_link = static_cast<std::uint32_t>(before) + 1;
    return server_status::success;
}

bool source_map::reserve_publish_contributions(std::size_t extra) noexcept {
    if (!bulk_next_link || active_root || finalized_value || extra > max_index - contributions.size()) return false;
    if (native_staging.enabled()) return true;
    try { contributions.reserve(contributions.size() + extra); return true; }
    catch (...) { return false; }
}

server_status source_map::append_native_producer_pattern(std::span<const file_id> files,
    std::size_t before,std::uint32_t& id) noexcept {
    if (!native_staging.enabled() || !bulk_next_link || !active_root || finalized_value || files.empty() ||
        before >= source_data_ref::slot_mask || before+1 != bulk_next_link)
        return server_status::project_configuration_invalid;
    if (files.size() > source_data_ref::slot_mask-before || files.size() > max_index-staged_size())
        return server_status::io_error;
    try {
        const auto counts=native_staging.prepare(files,id);
        if (!counts.empty() && counts.back().file.value()>file_ranges.size())
            file_ranges.resize(counts.back().file.value());
        for (auto c:counts) if (c.count>max_index-file_ranges[c.file.value()-1].count)
            return server_status::io_error;
        native_staging.append_pattern(id,before+1);
        for (auto c:counts) file_ranges[c.file.value()-1].count+=c.count;
        bulk_next_link+=static_cast<std::uint32_t>(files.size());
        return server_status::success;
    } catch (...) {return server_status::io_error;}
}

server_status source_map::append_new_link_range(
    std::span<const file_id> files, std::size_t before) noexcept {
    if (!bulk_next_link || !active_root || finalized_value || files.empty() ||
        before >= source_data_ref::slot_mask || before + 1 != bulk_next_link)
        return server_status::project_configuration_invalid;
    if (files.size() > source_data_ref::slot_mask - before ||
        files.size() > max_index - staged_size())
        return server_status::io_error;
    std::uint32_t max_file = 0;
    for (const auto file : files) {
        if (!file) return server_status::project_configuration_invalid;
        if (file.value() > max_file) max_file = file.value();
    }
    try {
        if (max_file > file_ranges.size()) file_ranges.resize(max_file);
        const auto start = contributions.size();
        // The final size was bounded above. If any per-file count overflows,
        // fail the entire deferred producer: its private staging map is dropped
        // and the Graph batch guard restores the original link prefix.
        contributions.resize(start + files.size());
        for (std::size_t i = 0; i < files.size(); ++i) {
            const auto file = files[i];
            auto& range = file_ranges[file.value()-1];
            if (range.count == max_index) return server_status::io_error;
            // WHERE is already bounded and contiguous. Encode provenance through
            // its public raw factory; only Graph may construct link_handle.
            const auto slot = static_cast<std::uint32_t>(before+i+1);
            contributions[start+i] = {file, source_data_ref::from_raw(
                (static_cast<std::uint32_t>(source_data_kind::link) <<
                    source_data_ref::kind_shift) | slot)};
            ++range.count;
        }
        native_staging.note_dense(start,files.size());
        bulk_next_link += static_cast<std::uint32_t>(files.size());
        return server_status::success;
    } catch (...) { return server_status::io_error; }
}

server_status source_map::append_new_link(file_id file, link_handle link) noexcept {
    const auto data = source_data_ref::link(link);
    if (!bulk_next_link || !active_root || finalized_value || !file || !data ||
        link.value() != bulk_next_link)
        return server_status::project_configuration_invalid;
    if (staged_size() >= max_index)
        return server_status::io_error;
    try {
        if (file.value() > file_ranges.size()) file_ranges.resize(file.value());
        auto& range = file_ranges[file.value()-1];
        if (range.count == max_index) return server_status::io_error;
        const auto start = contributions.size();
        contributions.push_back({file, data});
        native_staging.note_dense(start,1);
        ++range.count;
        ++bulk_next_link;
        return server_status::success;
    }
    catch (...) { return server_status::io_error; }
}

server_status source_map::add(
    file_id file,
    source_data_ref data) noexcept {
    if (bulk_next_link) return server_status::project_configuration_invalid;
    CW_SOURCE_PROFILE(provenance);

    if (!active_root ||
        finalized_value ||
        !file ||
        !data) {

        return server_status::
            project_configuration_invalid;
    }

    try {
        const auto owner_key =
            key(
                file,
                is_type(data)
                    ? data.slot()
                    : data.raw());

        const auto owner_hash =
            contribution_hash(
                owner_key);

        std::size_t owner_position = 0;

        if (!root_seen.empty()) {
            owner_position =
                contribution_position(
                    owner_key,
                    owner_hash);

            const auto& owner =
                root_seen[
                    owner_position];

            if (owner.generation ==
                root_seen_generation) {

                auto& existing =
                    contributions[
                        owner.position].data;

                if (is_type(data) &&
                    existing.kind() ==
                        source_data_kind::
                            type_declaration &&
                    data.kind() ==
                        source_data_kind::
                            type_definition) {

                    existing = data;
                }

                return server_status::success;
            }
        }

        if (contributions.size() >= max_index) {
            return server_status::io_error;
        }

        if (file.value() > file_ranges.size()) {
            file_ranges.resize(file.value());
        }

        auto& file_range =
            file_ranges[file.value() - 1];

        if (file_range.count == max_index) {
            return server_status::io_error;
        }

        const auto position =
            static_cast<std::uint32_t>(
                contributions.size());

        const auto previous_capacity =
            root_seen.size();

        grow_contribution_index();

        if (root_seen.size() != previous_capacity) {
            owner_position =
                contribution_position(
                    owner_key,
                    owner_hash);
        }

        contributions.push_back({
            file,
            data,
        });

        root_seen[owner_position] = {
            owner_key,
            position,
            root_seen_generation,
        };

        ++file_range.count;

        return server_status::success;
    }
    catch (...) {
        return server_status::io_error;
    }
}

server_status source_map::add_dependency(
    identity_ref identity) noexcept {
    CW_SOURCE_PROFILE(provenance);

    if (!identity) {
        return server_status::
            project_configuration_invalid;
    }

    if (identity.kind() ==
        identity_kind::type) {

        return add_dependency(
            source_dependency_ref::type(
                identity));
    }

    if (identity.kind() ==
        identity_kind::object) {

        return add_dependency(
            source_dependency_ref::object(
                identity));
    }

    return server_status::
        project_configuration_invalid;
}

server_status source_map::add_dependency(
    source_dependency_ref dependency) noexcept {
    if (bulk_next_link) return server_status::project_configuration_invalid;
    CW_SOURCE_PROFILE(provenance);

    if (!active_root ||
        finalized_value) {

        return server_status::
            project_configuration_invalid;
    }

    if (!capture_build_acceleration) {
        return server_status::success;
    }

    if (!dependency) {
        return server_status::
            project_configuration_invalid;
    }

    try {
        const auto inserted =
            root_dependency_seen.insert(
                dependency.raw());

        if (!inserted.second) {
            return server_status::success;
        }

        if (dependencies.size() >=
            max_index) {

            root_dependency_seen.erase(
                dependency.raw());

            return server_status::io_error;
        }

        dependencies.push_back(
            dependency);

        return server_status::success;
    }
    catch (...) {
        return server_status::io_error;
    }
}

server_status source_map::add_initialization(
    object_endpoint target) noexcept {
    if (bulk_next_link) return server_status::project_configuration_invalid;
    CW_SOURCE_PROFILE(provenance);

    if (!active_root ||
        finalized_value) {

        return server_status::
            project_configuration_invalid;
    }

    if (!capture_build_acceleration) {
        return server_status::success;
    }

    if (!target.object ||
        !target.member) {

        return server_status::
            project_configuration_invalid;
    }

    const auto key =
        (static_cast<std::uint64_t>(
             target.object.value()) << 32) |
        target.member.value();

    try {
        const auto inserted =
            root_initialization_seen.insert(
                key);

        if (!inserted.second) {
            return server_status::success;
        }

        if (initialization_targets.size() >=
            max_index) {

            root_initialization_seen.erase(
                key);

            return server_status::io_error;
        }

        initialization_targets.push_back(
            target);

        return server_status::success;
    }
    catch (...) {
        return server_status::io_error;
    }
}


server_status source_map::end_root() noexcept {

    if (!active_root ||
        finalized_value) {

        return server_status::
            project_configuration_invalid;
    }

    root_ranges[
        active_root.value() - 1] = {
            active_root_begin,
            static_cast<std::uint32_t>(
                staged_size() -
                active_root_begin),
        };

    root_dependency_ranges[
        active_root.value() - 1] = {
            active_dependency_begin,
            static_cast<std::uint32_t>(
                dependencies.size() -
                active_dependency_begin),
        };

    root_initialization_ranges[
        active_root.value() - 1] = {
            active_initialization_begin,
            static_cast<std::uint32_t>(
                initialization_targets.size() -
                active_initialization_begin),
        };

    completed_roots[
        active_root.value() - 1] =
            true;

    active_root = {};
    root_dependency_seen.clear();
    root_initialization_seen.clear();

    return server_status::success;
}

server_status source_map::merge_deferred_links(const source_map& staged) noexcept {
    if (bulk_next_link) return server_status::project_configuration_invalid;
    if (this == &staged || active_root || finalized_value ||
        staged.active_root || staged.finalized_value ||
        !staged.dependencies.empty() || !staged.initialization_targets.empty() ||
        staged.staged_size() > max_index - contributions.size()) {
        return server_status::project_configuration_invalid;
    }
    try {
        for (std::size_t i = 0; i < staged.completed_roots.size(); ++i) {
            if (staged.completed_roots[i] &&
                (i >= completed_roots.size() || !completed_roots[i]))
                return server_status::project_configuration_invalid;
        }
        for (const auto& entry : staged.contributions) {
            if (!entry.file || entry.data.kind() != source_data_kind::link || !entry.data)
                return server_status::project_configuration_invalid;
        }
        if (!staged.staged_size()) return server_status::success;

        // Preserve the original physical contribution order (Header roots
        // may precede Source roots with smaller file IDs). Empty roots must
        // precede a nonempty range starting at the same position.
        std::vector<std::size_t> order;
        order.reserve(completed_roots.size());
        for (std::size_t i = 0; i < completed_roots.size(); ++i)
            if (completed_roots[i]) order.push_back(i);
        std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
            const auto x = root_ranges[a], y = root_ranges[b];
            if (x.begin != y.begin) return x.begin < y.begin;
            if (x.count != y.count) return x.count < y.count;
            return a < b;
        });

        auto ranges = root_ranges;
        auto physical = file_ranges;
        if (physical.size() < staged.file_ranges.size())
            physical.resize(staged.file_ranges.size());
        for (std::size_t i = 0; i < staged.file_ranges.size(); ++i) {
            if (staged.file_ranges[i].count > max_index - physical[i].count)
                return server_status::io_error;
            physical[i].count += staged.file_ranges[i].count;
        }
        std::vector<source_contribution_record> merged;
        merged.reserve(contributions.size() + staged.staged_size());
        std::size_t consumed = 0, appended = 0;
        for (const auto index : order) {
            const auto old = root_ranges[index];
            if (old.begin != consumed || old.count > contributions.size() - consumed)
                return server_status::project_artifact_invalid;
            const auto begin = static_cast<std::uint32_t>(merged.size());
            merged.insert(merged.end(), contributions.begin() + old.begin,
                contributions.begin() + old.begin + old.count);
            consumed += old.count;
            if (index < staged.completed_roots.size() && staged.completed_roots[index]) {
                const auto extra = staged.root_ranges[index];
                if (extra.begin > staged.staged_size() ||
                    extra.count > staged.staged_size() - extra.begin)
                    return server_status::project_artifact_invalid;
                if (staged.native_staging.enabled()) {
                    static_assert(std::is_trivially_copyable_v<source_contribution_record> &&
                        std::is_standard_layout_v<source_contribution_record> &&
                        offsetof(source_contribution_record,file)==0 && offsetof(source_contribution_record,data)==4);
                    staged.native_staging.append_range(std::span<const source_contribution_record>{staged.contributions},
                        extra.begin,extra.count,merged,[](file_id file,std::uint32_t slot) {
                            return source_contribution_record{file,source_data_ref::from_raw(
                                (static_cast<std::uint32_t>(source_data_kind::link)<<source_data_ref::kind_shift)|slot)};
                        },
                            static_cast<std::uint32_t>(source_data_kind::link)<<source_data_ref::kind_shift);
                } else merged.insert(merged.end(), staged.contributions.begin() + extra.begin,
                    staged.contributions.begin() + extra.begin + extra.count);
                appended += extra.count;
            }
            ranges[index] = {begin, static_cast<std::uint32_t>(merged.size() - begin)};
        }
        if (consumed != contributions.size() || appended != staged.staged_size())
            return server_status::project_artifact_invalid;

        if (staged.native_staging.enabled()) std::fprintf(stderr,
            "NATIVE_PROVENANCE_STATS logical=%llu dense=%llu structural=%llu patterns=%llu capacity=%llu\n",
            (unsigned long long)staged.staged_size(),(unsigned long long)staged.contributions.size(),
            (unsigned long long)(staged.staged_size()-staged.contributions.size()),
            (unsigned long long)staged.native_staging.pattern_count(),
            (unsigned long long)(staged.contributions.capacity()*sizeof(source_contribution_record)+staged.native_staging.capacity_bytes()));
        if (staged.native_staging.enabled()) std::fprintf(stderr,"INTEGRATION_PROVENANCE mode=2\n");
        contributions.swap(merged);
        root_ranges.swap(ranges);
        file_ranges.swap(physical);
        return server_status::success;
    }
    catch (...) { return server_status::io_error; }
}

server_status source_map::finalize(
    std::size_t file_count,
    const identity_space& identities,
    const graph& G) noexcept {
    if (bulk_next_link) return server_status::project_configuration_invalid;

    if (active_root ||
        finalized_value ||
        file_count > max_index ||
        root_ranges.size() > file_count ||
        root_dependency_ranges.size() >
            file_count ||
        file_ranges.size() >
            file_count ||
        dependencies.size() > max_index) {

        return server_status::
            project_configuration_invalid;
    }

    try {
        root_ranges.resize(
            file_count);

        root_dependency_ranges.resize(
            file_count);

        root_initialization_ranges.resize(
            file_count);

        file_ranges.resize(
            file_count);

        if (capture_build_acceleration) {
            type_presence.assign(
                G.type_count(),
                {});

            object_presence.assign(
                G.object_count(),
                0);

            link_presence.assign(
                G.link_count(),
                0);
        }
        else {
            type_presence.clear();
            object_presence.clear();
            link_presence.clear();
            dependency_index.clear();
            dependent_roots.clear();
        }

        const auto increment =
            [](std::uint32_t& value) noexcept {

                if (value == max_index) {
                    return false;
                }

                ++value;
                return true;
            };

        std::size_t unique_dependency_count = 0;

        const auto grow_dependency_index =
            [&]() -> bool {

                std::size_t capacity = 8;

                if (!dependency_index.empty()) {
                    if (dependency_index.size() >
                        static_cast<std::size_t>(
                            max_index) / 2) {

                        return false;
                    }

                    capacity =
                        dependency_index.size() * 2;
                }

                if (capacity < 8 ||
                    capacity <=
                        dependency_index.size() ||
                    capacity >
                        static_cast<std::size_t>(
                            max_index)) {

                    return false;
                }

                std::vector<
                    source_dependency_index_slot>
                    replacement(
                        capacity);

                const auto mask =
                    capacity - 1;

                for (const auto& existing :
                     dependency_index) {

                    if (!existing.dependency) {
                        continue;
                    }

                    auto position =
                        static_cast<std::size_t>(
                            source_dependency_hash(
                                existing.dependency)) &
                        mask;

                    bool inserted = false;

                    for (std::size_t probe = 0;
                         probe < capacity;
                         ++probe) {

                        auto& slot =
                            replacement[
                                position];

                        if (!slot.dependency) {
                            slot =
                                existing;
                            inserted = true;
                            break;
                        }

                        position =
                            (position + 1) &
                            mask;
                    }

                    if (!inserted) {
                        return false;
                    }
                }

                dependency_index.swap(
                    replacement);

                return true;
            };

        const auto find_or_insert_slot =
            [&](source_dependency_ref dependency)
            -> source_dependency_index_slot* {

                if (!dependency) {
                    return nullptr;
                }

                for (;;) {
                    if (dependency_index.empty() ||
                        unique_dependency_count + 1 >
                            dependency_index.size() / 2) {

                        if (!grow_dependency_index()) {
                            return nullptr;
                        }
                    }

                    const auto mask =
                        dependency_index.size() - 1;

                    auto position =
                        static_cast<std::size_t>(
                            source_dependency_hash(
                                dependency)) &
                        mask;

                    for (std::size_t probe = 0;
                         probe <
                            dependency_index.size();
                         ++probe) {

                        auto& slot =
                            dependency_index[
                                position];

                        if (!slot.dependency) {
                            slot.dependency =
                                dependency;

                            ++unique_dependency_count;
                            return &slot;
                        }

                        if (slot.dependency ==
                            dependency) {

                            return &slot;
                        }

                        position =
                            (position + 1) &
                            mask;
                    }

                    if (!grow_dependency_index()) {
                        return nullptr;
                    }
                }
            };

        for (const auto dependency :
             dependencies) {

            const auto identity =
                identities.at_slot(
                    dependency.slot());

            const bool target_valid =
                identity &&
                identity.value() ==
                    dependency.raw() &&
                ((dependency.kind() ==
                      source_dependency_kind::type &&
                  static_cast<bool>(
                      G.find_type(identity))) ||
                 (dependency.kind() ==
                      source_dependency_kind::object &&
                  static_cast<bool>(
                      G.find_object(identity))));

            auto* slot =
                target_valid
                ? find_or_insert_slot(
                    dependency)
                : nullptr;

            if (slot == nullptr ||
                !increment(
                    slot->roots.count)) {

                return slot == nullptr
                    ? server_status::
                        project_artifact_invalid
                    : server_status::io_error;
            }
        }

        if ((dependencies.empty() &&
             (!dependency_index.empty() ||
              unique_dependency_count != 0)) ||
            (!dependencies.empty() &&
             (dependency_index.empty() ||
              unique_dependency_count == 0 ||
              unique_dependency_count >
                  dependency_index.size() / 2))) {

            return server_status::
                project_artifact_invalid;
        }

        std::uint32_t dependent_cursor = 0;

        for (auto& slot :
             dependency_index) {

            if (!slot.dependency) {
                if (slot.roots.begin != 0 ||
                    slot.roots.count != 0) {

                    return server_status::
                        project_artifact_invalid;
                }

                continue;
            }

            slot.roots.begin =
                dependent_cursor;

            if (slot.roots.count >
                max_index -
                    dependent_cursor) {

                return server_status::io_error;
            }

            dependent_cursor +=
                slot.roots.count;
        }

        if (dependent_cursor !=
            dependencies.size()) {

            return server_status::
                project_artifact_invalid;
        }

        dependent_roots.resize(
            dependencies.size());

        std::vector<std::uint32_t>
            next(
                dependency_index.size());

        for (std::size_t index = 0;
             index <
                dependency_index.size();
             ++index) {

            next[index] =
                dependency_index[
                    index].roots.begin;
        }

        const auto find_position =
            [&](source_dependency_ref dependency)
            -> std::size_t {

                if (!dependency ||
                    dependency_index.empty()) {

                    return dependency_index.size();
                }

                const auto mask =
                    dependency_index.size() - 1;

                auto position =
                    static_cast<std::size_t>(
                        source_dependency_hash(
                            dependency)) &
                    mask;

                for (std::size_t probe = 0;
                     probe <
                        dependency_index.size();
                     ++probe) {

                    const auto& slot =
                        dependency_index[
                            position];

                    if (!slot.dependency) {
                        return dependency_index.size();
                    }

                    if (slot.dependency ==
                        dependency) {

                        return position;
                    }

                    position =
                        (position + 1) &
                        mask;
                }

                return dependency_index.size();
            };

        for (std::size_t root_index = 0;
             root_index <
                root_dependency_ranges.size();
             ++root_index) {

            const auto range =
                root_dependency_ranges[
                    root_index];

            if (range.begin >
                    dependencies.size() ||
                range.count >
                    dependencies.size() -
                        range.begin) {

                return server_status::
                    project_artifact_invalid;
            }

            const file_id root{
                static_cast<std::uint32_t>(
                    root_index + 1)};

            for (std::uint32_t offset = 0;
                 offset <
                    range.count;
                 ++offset) {

                const auto dependency =
                    dependencies[
                        range.begin +
                        offset];

                const auto position =
                    find_position(
                        dependency);

                if (position >=
                    dependency_index.size()) {

                    return server_status::
                        project_artifact_invalid;
                }

                auto& cursor =
                    next[position];

                const auto& slot =
                    dependency_index[
                        position];

                if (cursor <
                        slot.roots.begin ||
                    cursor >=
                        slot.roots.begin +
                            slot.roots.count) {

                    return server_status::
                        project_artifact_invalid;
                }

                dependent_roots[
                    cursor++] =
                        root;
            }
        }

        // root_index traversal is ascending, so every reverse adjacency range
        // is emitted ascending without a sort.

        if (capture_build_acceleration) {
            for (const auto& contribution :
                 contributions) {

                if (!contribution.file ||
                    contribution.file.value() >
                        file_count) {

                    return server_status::
                        project_artifact_invalid;
                }

                if (is_type(
                        contribution.data)) {

                    const auto identity =
                        identities.at_slot(
                            contribution.data.slot());

                    if (!identity ||
                        identity.kind() !=
                            identity_kind::type) {

                        return server_status::
                            project_artifact_invalid;
                    }

                    const auto type =
                        G.find_type(identity);

                    if (!type) {
                        if (contribution.data.kind() !=
                            source_data_kind::
                                type_declaration) {

                            return server_status::
                                project_artifact_invalid;
                        }

                        // WHO-only declaration has no WHERE-indexed presence
                        // slot. Provenance remains in contributions.
                        continue;
                    }

                    const auto* entry =
                        G.find(type);

                    if (entry == nullptr) {
                        return server_status::
                            project_artifact_invalid;
                    }

                    auto& presence =
                        type_presence[
                            type.value() - 1];

                    if (!increment(
                            presence.declarations)) {

                        return server_status::io_error;
                    }

                    if (contribution.data.kind() ==
                        source_data_kind::
                            type_definition) {

                        if (!entry->defined()) {
                            return server_status::
                                project_artifact_invalid;
                        }

                        if (!increment(
                                presence.definitions)) {

                            return server_status::
                                io_error;
                        }
                    }

                    continue;
                }

                if (contribution.data.kind() ==
                    source_data_kind::object) {

                    const auto identity =
                        identities.at_slot(
                            contribution.data.slot());

                    const auto object =
                        identity.kind() ==
                            identity_kind::object
                        ? G.find_object(
                            identity)
                        : object_handle{};

                    if (!object) {
                        return server_status::
                            project_artifact_invalid;
                    }

                    if (!increment(
                            object_presence[
                                object.value() - 1])) {

                        return server_status::io_error;
                    }

                    continue;
                }

                if (contribution.data.slot() >
                    link_presence.size()) {

                    return server_status::
                        project_artifact_invalid;
                }

                if (!increment(
                        link_presence[
                            contribution.data.slot() -
                            1])) {

                    return server_status::io_error;
                }
            }

        }

        std::uint32_t cursor = 0;

        for (auto& range :
             file_ranges) {

            if (range.count >
                max_index -
                    cursor) {

                return server_status::io_error;
            }

            range.begin = cursor;
            cursor += range.count;
        }

        if (static_cast<std::size_t>(
                cursor) !=
            contributions.size()) {

            return server_status::
                project_artifact_invalid;
        }

        file_indices.resize(
            contributions.size());

        std::vector<std::uint32_t>
            file_next(
                file_count);

        for (std::size_t index = 0;
             index < file_count;
             ++index) {

            file_next[index] =
                file_ranges[index].begin;
        }

        for (std::size_t index = 0;
             index <
                contributions.size();
             ++index) {

            file_indices[
                file_next[
                    contributions[index].
                        file.value() - 1]++] =
                static_cast<std::uint32_t>(
                    index);
        }

        std::vector<contribution_slot>{}.swap(root_seen);
        root_seen_generation = 0;

        root_dependency_seen.clear();
        root_dependency_seen.rehash(0);

        root_initialization_seen.clear();
        root_initialization_seen.rehash(0);

        completed_roots.clear();

        finalized_value = true;

        return server_status::success;
    }
    catch (...) {
        return server_status::io_error;
    }
}

std::span<const source_contribution_record>
source_map::root(
    file_id id) const noexcept {

    if (!finalized_value ||
        !id ||
        id.value() >
            root_ranges.size()) {

        return {};
    }

    const auto range =
        root_ranges[
            id.value() - 1];

    return std::span<
        const source_contribution_record>{
            contributions}
        .subspan(
            range.begin,
            range.count);
}

bool source_map::file(
    file_id id,
    source_map_file_view& output) const noexcept {

    output = {};

    if (!finalized_value ||
        !id ||
        id.value() >
            file_ranges.size()) {

        return false;
    }

    const auto range =
        file_ranges[
            id.value() - 1];

    output.contributions =
        contributions;

    output.indices =
        std::span<
            const std::uint32_t>{
                file_indices}
            .subspan(
                range.begin,
                range.count);

    return true;
}

std::span<const source_dependency_ref>
source_map::root_dependencies(
    file_id root) const noexcept {

    if (!finalized_value ||
        !root ||
        root.value() >
            root_dependency_ranges.size()) {

        return {};
    }

    const auto range =
        root_dependency_ranges[
            root.value() - 1];

    return std::span<
        const source_dependency_ref>{
            dependencies}
        .subspan(
            range.begin,
            range.count);
}

std::span<const object_endpoint>
source_map::root_initializations(
    file_id root) const noexcept {

    if (!finalized_value ||
        !root ||
        root.value() >
            root_initialization_ranges.size()) {

        return {};
    }

    const auto range =
        root_initialization_ranges[
            root.value() - 1];

    return std::span<
        const object_endpoint>{
            initialization_targets}
        .subspan(
            range.begin,
            range.count);
}


std::span<const file_id>
source_map::dependents(
    source_dependency_ref dependency) const noexcept {

    if (!finalized_value ||
        !dependency ||
        dependency_index.empty()) {

        return {};
    }

    const auto mask =
        dependency_index.size() - 1;

    auto position =
        static_cast<std::size_t>(
            source_dependency_hash(
                dependency)) &
        mask;

    for (std::size_t probe = 0;
         probe <
            dependency_index.size();
         ++probe) {

        const auto& slot =
            dependency_index[
                position];

        if (!slot.dependency) {
            return {};
        }

        if (slot.dependency ==
            dependency) {

            return std::span<const file_id>{
                dependent_roots}
                .subspan(
                    slot.roots.begin,
                    slot.roots.count);
        }

        position =
            (position + 1) &
            mask;
    }

    return {};
}

}
