#include "compiled_project_build.hpp"
#include "crc64_ecma.hpp"

#include <array>
#include <cstring>
#include <limits>

namespace cw::server {
namespace {

constexpr std::size_t sparse_directory_offset =
    compiled_project_header_size;

constexpr std::size_t sparse_header_type_count_offset = 64;
constexpr std::size_t sparse_header_object_count_offset = 72;
constexpr std::size_t sparse_header_link_count_offset = 80;
constexpr std::size_t sparse_header_crc_offset = 248;

constexpr std::uint32_t sparse_type_record_size = 20;
constexpr std::uint32_t sparse_member_record_size = 12;
constexpr std::uint32_t sparse_construction_record_size = 16;
constexpr std::uint32_t sparse_base_record_size = 8;
constexpr std::uint32_t sparse_object_record_size = 8;
constexpr std::uint32_t sparse_link_record_size = 16;
constexpr std::uint32_t sparse_graph_identity_record_size = 4;
constexpr std::uint32_t sparse_index_record_size = 8;

constexpr std::uint32_t sparse_location_inactive_kind = 3u;
constexpr std::uint32_t sparse_link_inactive_flag = 0x80000000u;
constexpr std::uint32_t sparse_link_state_mask = 0xc0000000u;

[[nodiscard]] constexpr std::size_t sparse_section_index(
    compiled_project_section kind) noexcept {

    return static_cast<std::size_t>(
        static_cast<std::uint32_t>(
            kind) - 1);
}

[[nodiscard]] std::uint32_t sparse_read_u32(
    const std::byte* source) noexcept {

    std::uint32_t value = 0;

    for (std::uint32_t index = 0;
         index < 4;
         ++index) {

        value |=
            static_cast<std::uint32_t>(
                std::to_integer<std::uint8_t>(
                    source[index]))
            << (index * 8);
    }

    return value;
}

[[nodiscard]] std::uint64_t sparse_read_u64(
    const std::byte* source) noexcept {

    std::uint64_t value = 0;

    for (std::uint32_t index = 0;
         index < 8;
         ++index) {

        value |=
            static_cast<std::uint64_t>(
                std::to_integer<std::uint8_t>(
                    source[index]))
            << (index * 8);
    }

    return value;
}

void sparse_write_u16(
    std::byte* target,
    std::uint16_t value) noexcept {

    target[0] =
        static_cast<std::byte>(
            value & 0xffu);

    target[1] =
        static_cast<std::byte>(
            (value >> 8) & 0xffu);
}

void sparse_write_u32(
    std::byte* target,
    std::uint32_t value) noexcept {

    for (std::uint32_t index = 0;
         index < 4;
         ++index) {

        target[index] =
            static_cast<std::byte>(
                (value >> (index * 8)) &
                0xffu);
    }
}

void sparse_write_u64(
    std::byte* target,
    std::uint64_t value) noexcept {

    for (std::uint32_t index = 0;
         index < 8;
         ++index) {

        target[index] =
            static_cast<std::byte>(
                (value >> (index * 8)) &
                0xffu);
    }
}

[[nodiscard]] constexpr std::uint64_t sparse_mix64(
    std::uint64_t value) noexcept {

    value ^= value >> 30;
    value *= 0xbf58476d1ce4e5b9ULL;
    value ^= value >> 27;
    value *= 0x94d049bb133111ebULL;
    value ^= value >> 31;

    return value;
}

[[nodiscard]] std::uint64_t sparse_link_target_hash(
    object_endpoint target) noexcept {

    const auto key =
        (static_cast<std::uint64_t>(
             target.object.value()) << 32) |
        (static_cast<std::uint64_t>(
             target.member.value()) +
         1);

    return sparse_mix64(key);
}

[[nodiscard]] std::uint32_t sparse_fingerprint(
    std::uint64_t hash) noexcept {

    auto value =
        static_cast<std::uint32_t>(
            hash ^ (hash >> 32));

    return value == 0
        ? 1
        : value;
}

struct sparse_section final {
    std::byte* data = nullptr;
    std::uint64_t count = 0;
    std::uint32_t record_size = 0;
};

[[nodiscard]] bool sparse_section_at(
    std::span<std::byte> image,
    compiled_project_section kind,
    std::uint32_t expected_record_size,
    sparse_section& output) noexcept {

    output = {};

    const auto index =
        sparse_section_index(kind);

    if (index >=
        compiled_project_directory_count) {

        return false;
    }

    const auto* entry =
        image.data() +
        sparse_directory_offset +
        index *
            compiled_project_directory_entry_size;

    if (sparse_read_u32(entry) !=
            static_cast<std::uint32_t>(
                kind) ||
        sparse_read_u32(
            entry + 4) !=
            expected_record_size) {

        return false;
    }

    const auto offset =
        sparse_read_u64(
            entry + 8);

    const auto count =
        sparse_read_u64(
            entry + 16);

    if (count != 0 &&
        expected_record_size >
            (std::numeric_limits<
                std::uint64_t>::max)() /
                count) {

        return false;
    }

    const auto byte_count =
        count *
        expected_record_size;

    if (offset >
            image.size() ||
        byte_count >
            image.size() -
                static_cast<std::size_t>(
                    offset)) {

        return false;
    }

    output = {
        image.data() +
            static_cast<std::size_t>(
                offset),
        count,
        expected_record_size,
    };

    return true;
}

[[nodiscard]] std::uint32_t sparse_graph_location(
    std::uint32_t kind,
    std::uint32_t slot) noexcept {

    return kind != 0 &&
        kind <=
            sparse_location_inactive_kind &&
        slot != 0 &&
        slot <=
            type_ref::maximum_payload
        ? (kind << 30) | slot
        : 0;
}

void sparse_encode_type(
    std::byte* target,
    const type_entry& value) noexcept {

    sparse_write_u32(
        target,
        value.members.begin);

    sparse_write_u32(
        target + 4,
        value.members.count);

    sparse_write_u32(
        target + 8,
        value.bases.begin);

    sparse_write_u32(
        target + 12,
        value.bases.count);

    target[16] =
        static_cast<std::byte>(
            static_cast<std::uint8_t>(
                value.kind));

    target[17] =
        static_cast<std::byte>(
            static_cast<std::uint8_t>(
                value.record_kind));

    sparse_write_u16(
        target + 18,
        value.flags);
}

void sparse_encode_member(
    std::byte* target,
    const member_record& value) noexcept {

    sparse_write_u32(
        target,
        value.name.value());

    sparse_write_u32(
        target + 4,
        value.type.value());

    target[8] =
        static_cast<std::byte>(
            static_cast<std::uint8_t>(
                value.access));

    target[9] = std::byte{0};
    target[10] = std::byte{0};
    target[11] = std::byte{0};
}

void sparse_encode_construction(
    std::byte* target,
    const construction_value& value) noexcept {

    sparse_write_u32(
        target,
        value.low);

    sparse_write_u32(
        target + 4,
        value.high);

    sparse_write_u32(
        target + 8,
        value.operand);

    sparse_write_u32(
        target + 12,
        static_cast<std::uint32_t>(
            value.kind));
}

void sparse_encode_base(
    std::byte* target,
    const base_record& value) noexcept {

    sparse_write_u32(
        target,
        value.type.value());

    target[4] =
        static_cast<std::byte>(
            static_cast<std::uint8_t>(
                value.access));

    target[5] =
        static_cast<std::byte>(
            value.flags);

    sparse_write_u16(
        target + 6,
        0);
}

void sparse_encode_object(
    std::byte* target,
    const object_entry& value) noexcept {

    sparse_write_u32(
        target,
        value.type.value());

    sparse_write_u32(
        target + 4,
        value.state);
}

void sparse_encode_link(
    std::byte* target,
    const link_record& value) noexcept {

    sparse_write_u32(
        target,
        value.source.object.value());

    sparse_write_u32(
        target + 4,
        value.source.member.value());

    sparse_write_u32(
        target + 8,
        value.target.object.value());

    sparse_write_u32(
        target + 12,
        value.target.member.value());
}

struct sparse_fixed_write_context final {
    std::span<std::byte> image;
    const graph_delta* graph = nullptr;
    sparse_section types;
    sparse_section type_identities;
    sparse_section members;
    sparse_section member_construction;
    sparse_section bases;
    sparse_section objects;
    sparse_section object_identities;
    sparse_section object_construction;
    sparse_section links;
    sparse_section graph_identity;
    sparse_section link_target_index;
    std::size_t reused_members = 0;
    std::size_t reused_bases = 0;
    std::size_t reused_object_construction = 0;
};

[[nodiscard]] bool sparse_find_link_index_slot(
    sparse_fixed_write_context& context,
    object_endpoint target,
    link_handle handle,
    std::byte*& output) noexcept {

    output = nullptr;

    const auto count =
        context.link_target_index.count;

    if (count == 0 ||
        (count &
            (count - 1)) != 0) {

        return false;
    }

    const auto hash =
        sparse_link_target_hash(
            target);

    const auto fingerprint =
        sparse_fingerprint(
            hash);

    const auto mask =
        count - 1;

    auto position =
        hash &
        mask;

    for (std::uint64_t probe = 0;
         probe < count;
         ++probe) {

        auto* slot =
            context.link_target_index.data +
            static_cast<std::size_t>(
                position) *
                sparse_index_record_size;

        const auto raw =
            sparse_read_u32(
                slot + 4);

        if (raw == 0) {
            return false;
        }

        if (sparse_read_u32(slot) ==
                fingerprint &&
            (raw &
                link_handle::maximum_slot) ==
                handle.value()) {

            const auto state =
                raw &
                sparse_link_state_mask;

            if (state != 0 &&
                state !=
                    sparse_link_inactive_flag) {

                return false;
            }

            output = slot;
            return true;
        }

        position =
            (position + 1) &
            mask;
    }

    return false;
}

[[nodiscard]] server_status sparse_write_type_change(
    void* opaque,
    const graph_delta_type_change& change) noexcept {

    auto& context =
        *static_cast<
            sparse_fixed_write_context*>(
                opaque);

    if (change.kind !=
            graph_delta_change_kind::patch ||
        !change.handle ||
        change.handle.value() >
            context.types.count ||
        change.handle.value() >
            context.type_identities.count ||
        !change.identity ||
        change.identity.kind() !=
            identity_kind::type ||
        change.identity.slot() >=
            context.graph_identity.count) {

        return server_status::
            project_artifact_invalid;
    }

    const auto physical =
        static_cast<std::size_t>(
            change.handle.value() - 1);

    if (sparse_read_u32(
            context.type_identities.data +
            physical * 4) !=
        change.identity.value()) {

        return server_status::
            project_artifact_invalid;
    }

    auto* location =
        context.graph_identity.data +
        static_cast<std::size_t>(
            change.identity.slot()) * 4;

    if (change.live) {
        type_entry persisted =
            change.value;

        const auto* old_record =
            context.types.data +
            physical *
                sparse_type_record_size;

        const graph_range old_members{
            sparse_read_u32(
                old_record),
            sparse_read_u32(
                old_record + 4),
        };

        const graph_range old_bases{
            sparse_read_u32(
                old_record + 8),
            sparse_read_u32(
                old_record + 12),
        };

        const auto member_append =
            context.graph->member_entries();

        const auto construction_append =
            context.graph->
                member_construction_entries();

        if (change.value.members.count != 0 &&
            change.value.members.begin >=
                context.members.count) {

            const auto source_begin =
                static_cast<std::size_t>(
                    change.value.members.begin -
                    context.members.count);

            const auto count =
                static_cast<std::size_t>(
                    change.value.members.count);

            if (old_members.count !=
                    change.value.members.count ||
                old_members.begin >
                    context.members.count ||
                count >
                    context.members.count -
                        old_members.begin ||
                source_begin >
                    member_append.size() ||
                count >
                    member_append.size() -
                        source_begin ||
                source_begin >
                    construction_append.size() ||
                count >
                    construction_append.size() -
                        source_begin) {

                return server_status::
                    project_artifact_invalid;
            }

            for (std::size_t index = 0;
                 index < count;
                 ++index) {

                const auto old_logical =
                    static_cast<std::size_t>(
                        old_members.begin) +
                    index;

                const auto* old_member =
                    context.members.data +
                    old_logical *
                        sparse_member_record_size;

                const auto& replacement =
                    member_append[
                        source_begin + index];

                if (sparse_read_u32(
                        old_member) !=
                    replacement.name.value()) {

                    return server_status::
                        project_artifact_invalid;
                }

                sparse_encode_member(
                    context.members.data +
                    old_logical *
                        sparse_member_record_size,
                    replacement);

                sparse_encode_construction(
                    context.member_construction.data +
                    old_logical *
                        sparse_construction_record_size,
                    construction_append[
                        source_begin + index]);
            }

            persisted.members =
                old_members;

            context.reused_members +=
                count;
        }

        const auto base_append =
            context.graph->base_entries();

        if (change.value.bases.count != 0 &&
            change.value.bases.begin >=
                context.bases.count) {

            const auto source_begin =
                static_cast<std::size_t>(
                    change.value.bases.begin -
                    context.bases.count);

            const auto count =
                static_cast<std::size_t>(
                    change.value.bases.count);

            if (old_bases.count !=
                    change.value.bases.count ||
                old_bases.begin >
                    context.bases.count ||
                count >
                    context.bases.count -
                        old_bases.begin ||
                source_begin >
                    base_append.size() ||
                count >
                    base_append.size() -
                        source_begin) {

                return server_status::
                    project_artifact_invalid;
            }

            for (std::size_t index = 0;
                 index < count;
                 ++index) {

                sparse_encode_base(
                    context.bases.data +
                    (static_cast<std::size_t>(
                         old_bases.begin) +
                     index) *
                        sparse_base_record_size,
                    base_append[
                        source_begin + index]);
            }

            persisted.bases =
                old_bases;

            context.reused_bases +=
                count;
        }

        sparse_encode_type(
            context.types.data +
            physical *
                sparse_type_record_size,
            persisted);

        sparse_write_u32(
            location,
            sparse_graph_location(
                1,
                change.handle.value()));
    }
    else {
        sparse_write_u32(
            location,
            sparse_graph_location(
                sparse_location_inactive_kind,
                change.handle.value()));
    }

    return server_status::success;
}

[[nodiscard]] server_status sparse_write_object_change(
    void* opaque,
    const graph_delta_object_change& change) noexcept {

    auto& context =
        *static_cast<
            sparse_fixed_write_context*>(
                opaque);

    if (change.kind !=
            graph_delta_change_kind::patch ||
        !change.handle ||
        change.handle.value() >
            context.objects.count ||
        change.handle.value() >
            context.object_identities.count ||
        !change.identity ||
        change.identity.kind() !=
            identity_kind::object ||
        change.identity.slot() >=
            context.graph_identity.count) {

        return server_status::
            project_artifact_invalid;
    }

    const auto physical =
        static_cast<std::size_t>(
            change.handle.value() - 1);

    if (sparse_read_u32(
            context.object_identities.data +
            physical * 4) !=
        change.identity.value()) {

        return server_status::
            project_artifact_invalid;
    }

    auto* location =
        context.graph_identity.data +
        static_cast<std::size_t>(
            change.identity.slot()) * 4;

    if (change.live) {
        if (physical >=
            context.object_construction.count) {

            return server_status::project_artifact_invalid;
        }

        object_entry persisted = change.value;

        const auto new_construction_slot =
            change.value.construction_slot();

        if (change.value.non_default_initializer()) {
            if (new_construction_slot >
                context.object_construction.count) {

                const auto construction_append =
                    context.graph->object_construction_entries();

                const auto source_index =
                    static_cast<std::size_t>(
                        new_construction_slot -
                        context.object_construction.count - 1);

                if (source_index >= construction_append.size() ||
                    construction_append[source_index] !=
                        change.construction) {

                    return server_status::project_artifact_invalid;
                }

                ++context.reused_object_construction;
            }

            sparse_encode_construction(
                context.object_construction.data +
                physical * sparse_construction_record_size,
                change.construction);

            persisted.state =
                (change.value.state & graph_object_flag_mask) |
                change.handle.value();
        }
        else {
            sparse_encode_construction(
                context.object_construction.data +
                physical * sparse_construction_record_size,
                construction_value{});

            persisted.state =
                change.value.state & graph_object_flag_mask;
        }

        sparse_encode_object(
            context.objects.data +
            physical * sparse_object_record_size,
            persisted);

        sparse_write_u32(
            location,
            sparse_graph_location(2, change.handle.value()));
    }
    else {
        sparse_write_u32(
            location,
            sparse_graph_location(
                sparse_location_inactive_kind,
                change.handle.value()));
    }

    return server_status::success;
}

[[nodiscard]] server_status sparse_write_link_change(
    void* opaque,
    const graph_delta_link_change& change) noexcept {

    auto& context =
        *static_cast<
            sparse_fixed_write_context*>(
                opaque);

    if (change.kind !=
            graph_delta_change_kind::patch ||
        !change.handle ||
        change.handle.value() >
            context.links.count) {

        return server_status::
            project_artifact_invalid;
    }

    std::byte* index_slot = nullptr;

    if (!sparse_find_link_index_slot(
            context,
            change.value.target,
            change.handle,
            index_slot) ||
        index_slot == nullptr) {

        return server_status::
            project_artifact_invalid;
    }

    if (change.live) {
        sparse_encode_link(
            context.links.data +
            static_cast<std::size_t>(
                change.handle.value() - 1) *
                sparse_link_record_size,
            change.value);

        sparse_write_u32(
            index_slot + 4,
            change.handle.value());
    }
    else {
        sparse_write_u32(
            index_slot + 4,
            sparse_link_inactive_flag |
                change.handle.value());
    }

    return server_status::success;
}

}


compiled_project_image_result
prepare_compiled_project_graph_write_plan(
    const graph_delta& G,
    compiled_project_graph_write_plan& output) noexcept {

    output = {};

    const auto make_slot_append =
        [](
            std::size_t total,
            std::size_t appended,
            std::uint32_t maximum,
            compiled_project_slot_append& range) noexcept {

            range = {};

            if (appended > total ||
                total > maximum ||
                appended >
                    (std::numeric_limits<
                        std::uint32_t>::max)()) {

                return false;
            }

            if (appended == 0) {
                return true;
            }

            const auto baseline =
                total - appended;

            if (baseline >= maximum) {
                return false;
            }

            range.first_slot =
                static_cast<std::uint32_t>(
                    baseline + 1);

            range.count =
                static_cast<std::uint32_t>(
                    appended);

            return true;
        };

    const auto make_index_append =
        [](
            std::size_t total,
            std::size_t appended,
            compiled_project_index_append& range) noexcept {

            range = {};

            if (appended > total ||
                total >
                    (std::numeric_limits<
                        std::uint32_t>::max)() ||
                appended >
                    (std::numeric_limits<
                        std::uint32_t>::max)()) {

                return false;
            }

            range.begin =
                static_cast<std::uint32_t>(
                    total - appended);

            range.count =
                static_cast<std::uint32_t>(
                    appended);

            return true;
        };

    const auto type_append =
        G.type_entries();

    const auto type_identity_append =
        G.type_identity_entries();

    const auto member_append =
        G.member_entries();

    const auto member_construction_append =
        G.member_construction_entries();

    const auto base_append =
        G.base_entries();

    const auto object_append =
        G.object_entries();

    const auto object_identity_append =
        G.object_identity_entries();

    const auto object_construction_append =
        G.object_construction_entries();

    const auto link_append =
        G.link_entries();

    const auto derived_append =
        G.derived_type_entries();

    const auto endpoint_path_append =
        G.endpoint_path_entries();

    const auto endpoint_path_step_append =
        G.endpoint_path_step_entries();

    if (type_append.size() !=
            type_identity_append.size() ||
        member_append.size() !=
            member_construction_append.size() ||
        object_append.size() !=
            object_identity_append.size() ||
        G.type_patch_count() >
            (std::numeric_limits<
                std::uint32_t>::max)() ||
        G.object_patch_count() >
            (std::numeric_limits<
                std::uint32_t>::max)() ||
        G.link_patch_count() >
            (std::numeric_limits<
                std::uint32_t>::max)() ||
        G.initialization_change_count() >
            (std::numeric_limits<
                std::uint32_t>::max)()) {

        return compiled_project_image_result::
            invalid_state;
    }

    if (!make_slot_append(
            G.type_count(),
            type_append.size(),
            type_handle::maximum_slot,
            output.appended_types) ||
        !make_index_append(
            G.member_count(),
            member_append.size(),
            output.appended_members) ||
        !make_index_append(
            G.base_count(),
            base_append.size(),
            output.appended_bases) ||
        !make_slot_append(
            G.object_count(),
            object_append.size(),
            object_handle::maximum_slot,
            output.appended_objects) ||
        !make_slot_append(
            G.object_construction_count(),
            object_construction_append.size(),
            graph_object_construction_slot_mask,
            output.appended_object_construction) ||
        !make_slot_append(
            G.link_count(),
            link_append.size(),
            link_handle::maximum_slot,
            output.appended_links) ||
        !make_slot_append(
            G.derived_type_count(),
            derived_append.size(),
            type_ref::maximum_payload,
            output.appended_derived_types) ||
        !make_slot_append(
            G.endpoint_path_count(),
            endpoint_path_append.size(),
            endpoint_path_handle::maximum_slot,
            output.appended_endpoint_paths) ||
        !make_index_append(
            G.endpoint_path_step_count(),
            endpoint_path_step_append.size(),
            output.appended_endpoint_path_steps)) {

        output = {};
        return compiled_project_image_result::
            invalid_state;
    }

    output.type_patch_count =
        static_cast<std::uint32_t>(
            G.type_patch_count());

    output.object_patch_count =
        static_cast<std::uint32_t>(
            G.object_patch_count());

    output.link_patch_count =
        static_cast<std::uint32_t>(
            G.link_patch_count());

    output.initialization_change_count =
        static_cast<std::uint32_t>(
            G.initialization_change_count());

    std::size_t payload_bytes = 0;

    const auto add_bytes =
        [&payload_bytes](
            std::size_t count,
            std::size_t record_size) noexcept {

            if (count != 0 &&
                record_size >
                    (std::numeric_limits<
                        std::size_t>::max)() /
                        count) {

                return false;
            }

            const auto bytes =
                count * record_size;

            if (payload_bytes >
                (std::numeric_limits<
                    std::size_t>::max)() -
                    bytes) {

                return false;
            }

            payload_bytes +=
                bytes;

            return true;
        };

    if (!add_bytes(
            output.type_patch_count,
            sizeof(type_entry)) ||
        !add_bytes(
            output.object_patch_count,
            sizeof(object_entry)) ||
        !add_bytes(
            output.link_patch_count,
            sizeof(link_record)) ||
        !add_bytes(
            output.initialization_change_count,
            sizeof(object_initialization_record)) ||
        !add_bytes(
            type_append.size(),
            sizeof(type_entry) +
                sizeof(identity_ref)) ||
        !add_bytes(
            member_append.size(),
            sizeof(member_record) +
                sizeof(construction_value)) ||
        !add_bytes(
            base_append.size(),
            sizeof(base_record)) ||
        !add_bytes(
            object_append.size(),
            sizeof(object_entry) +
                sizeof(identity_ref)) ||
        !add_bytes(
            object_construction_append.size(),
            sizeof(construction_value)) ||
        !add_bytes(
            link_append.size(),
            sizeof(link_record)) ||
        !add_bytes(
            derived_append.size(),
            sizeof(derived_type_record)) ||
        !add_bytes(
            endpoint_path_append.size(),
            sizeof(endpoint_path_record)) ||
        !add_bytes(
            endpoint_path_step_append.size(),
            sizeof(endpoint_path_step))) {

        output = {};
        return compiled_project_image_result::
            failed;
    }

    output.graph_payload_bytes =
        payload_bytes;

    return compiled_project_image_result::
        success;
}


compiled_project_image_result
apply_compiled_project_graph_fixed_writes(
    const graph_delta& G,
    std::span<std::byte> image) noexcept {
    if (image.size() >= 12 && image[8] == std::byte{33} &&
        image[9] == std::byte{0} && image[10] == std::byte{0} && image[11] == std::byte{0})
        return compiled_project_image_result::invalid_state;

    compiled_project_view validation;

    if (validation.bind(
            image) !=
        compiled_project_image_result::
            success) {

        return compiled_project_image_result::
            invalid_image;
    }

    compiled_project_graph_write_plan plan;

    const auto prepared =
        prepare_compiled_project_graph_write_plan(
            G,
            plan);

    if (prepared !=
        compiled_project_image_result::
            success) {

        return prepared;
    }

    if (plan.initialization_change_count != 0 ||
        plan.appended_types.count != 0 ||
        plan.appended_objects.count != 0 ||
        plan.appended_links.count != 0 ||
        plan.appended_derived_types.count != 0 ||
        plan.appended_endpoint_paths.count != 0 ||
        plan.appended_endpoint_path_steps.count != 0) {

        return compiled_project_image_result::
            invalid_state;
    }

    sparse_fixed_write_context context{
        image,
        &G,
    };

    if (!sparse_section_at(
            image,
            compiled_project_section::types,
            sparse_type_record_size,
            context.types) ||
        !sparse_section_at(
            image,
            compiled_project_section::
                type_identities,
            4,
            context.type_identities) ||
        !sparse_section_at(
            image,
            compiled_project_section::members,
            sparse_member_record_size,
            context.members) ||
        !sparse_section_at(
            image,
            compiled_project_section::
                member_construction,
            sparse_construction_record_size,
            context.member_construction) ||
        !sparse_section_at(
            image,
            compiled_project_section::bases,
            sparse_base_record_size,
            context.bases) ||
        !sparse_section_at(
            image,
            compiled_project_section::objects,
            sparse_object_record_size,
            context.objects) ||
        !sparse_section_at(
            image,
            compiled_project_section::
                object_identities,
            4,
            context.object_identities) ||
        !sparse_section_at(
            image,
            compiled_project_section::
                object_construction,
            sparse_construction_record_size,
            context.object_construction) ||
        !sparse_section_at(
            image,
            compiled_project_section::links,
            sparse_link_record_size,
            context.links) ||
        !sparse_section_at(
            image,
            compiled_project_section::
                graph_identity_index,
            sparse_graph_identity_record_size,
            context.graph_identity) ||
        !sparse_section_at(
            image,
            compiled_project_section::
                link_target_index,
            sparse_index_record_size,
            context.link_target_index)) {

        return compiled_project_image_result::
            invalid_image;
    }

    if (!succeeded(
            G.visit_type_changes(
                &context,
                sparse_write_type_change)) ||
        !succeeded(
            G.visit_object_changes(
                &context,
                sparse_write_object_change)) ||
        !succeeded(
            G.visit_link_changes(
                &context,
                sparse_write_link_change))) {

        return compiled_project_image_result::
            invalid_state;
    }

    if (context.reused_members !=
            G.member_entries().size() ||
        context.reused_members !=
            G.member_construction_entries().size() ||
        context.reused_bases !=
            G.base_entries().size() ||
        context.reused_object_construction !=
            G.object_construction_entries().size()) {

        return compiled_project_image_result::
            invalid_state;
    }

    sparse_write_u64(
        image.data() +
            sparse_header_type_count_offset,
        G.live_type_count());

    sparse_write_u64(
        image.data() +
            sparse_header_object_count_offset,
        G.live_object_count());

    sparse_write_u64(
        image.data() +
            sparse_header_link_count_offset,
        G.live_link_count());

    std::array<
        std::byte,
        compiled_project_header_size>
        header{};

    std::memcpy(
        header.data(),
        image.data(),
        header.size());

    sparse_write_u64(
        header.data() +
            sparse_header_crc_offset,
        0);

    sparse_write_u64(
        image.data() +
            sparse_header_crc_offset,
        persistence_crc64(
            header));

    compiled_project_view rebound;

    return rebound.bind(
        image);
}


compiled_project_image_result
apply_compiled_project_graph_object_write(
    const graph_delta& G,
    const graph_delta_object_change& change,
    std::span<std::byte> image) noexcept {

    compiled_project_view validation;

    if (validation.bind(
            image) !=
        compiled_project_image_result::
            success) {

        return compiled_project_image_result::
            invalid_image;
    }

    if (change.kind !=
        graph_delta_change_kind::patch) {

        return compiled_project_image_result::
            invalid_state;
    }

    sparse_fixed_write_context context{
        image,
        &G,
    };

    if (!sparse_section_at(
            image,
            compiled_project_section::objects,
            sparse_object_record_size,
            context.objects) ||
        !sparse_section_at(
            image,
            compiled_project_section::
                object_identities,
            4,
            context.object_identities) ||
        !sparse_section_at(
            image,
            compiled_project_section::
                object_construction,
            sparse_construction_record_size,
            context.object_construction) ||
        !sparse_section_at(
            image,
            compiled_project_section::
                graph_identity_index,
            sparse_graph_identity_record_size,
            context.graph_identity)) {

        return compiled_project_image_result::
            invalid_image;
    }

    const auto written =
        sparse_write_object_change(
            &context,
            change);

    if (!succeeded(written)) {
        return compiled_project_image_result::
            invalid_state;
    }

    sparse_write_u64(
        image.data() +
            sparse_header_type_count_offset,
        G.live_type_count());

    sparse_write_u64(
        image.data() +
            sparse_header_object_count_offset,
        G.live_object_count());

    sparse_write_u64(
        image.data() +
            sparse_header_link_count_offset,
        G.live_link_count());

    std::array<
        std::byte,
        compiled_project_header_size>
        header{};

    std::memcpy(
        header.data(),
        image.data(),
        header.size());

    sparse_write_u64(
        header.data() +
            sparse_header_crc_offset,
        0);

    sparse_write_u64(
        image.data() +
            sparse_header_crc_offset,
        persistence_crc64(
            header));

    compiled_project_view rebound;

    return rebound.bind(
        image);
}

}
