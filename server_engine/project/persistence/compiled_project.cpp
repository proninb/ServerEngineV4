#include "../publish_production_options.hpp"
#include "byte_patch.hpp"
#include "../graph/enum_semantics.hpp"
#include "compiled_project.hpp"
#include "../graph/construction_semantics.hpp"
#include "../graph/constructor_member_lookup.hpp"
#include "../../filesystem_path.hpp"
#include "crc64_ecma.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <source_location>

// COMPILED-BIND-LIFETIME-01: diagnostic-only, no cached trust or skipped checks.
namespace cw_bind_lifetime_profile {
inline bool enabled() noexcept {
    static const bool value = []() noexcept {
#ifdef _MSC_VER
        char flag[8]{};
        std::size_t size = 0;
        return ::cw::server::production_publish::getenv_option_s(&size, flag, sizeof(flag), "CW_BIND_LIFETIME_PROFILE") == 0 && size == 2 && flag[0] == '1';
#else
        const char* flag = ::cw::server::production_publish::option("CW_BIND_LIFETIME_PROFILE");
        return flag && flag[0] == '1' && flag[1] == '\0';
#endif
    }();
    return value;
}
inline std::atomic<unsigned long long> sequence{0};
inline thread_local unsigned long long current = 0;
struct Scope final {
    using clock = std::chrono::steady_clock;
    const char* phase;
    std::source_location caller;
    const void* address;
    std::size_t size;
    unsigned long long id = 0, parent = 0;
    clock::time_point start{};
    Scope(const char* label, std::span<const std::byte> image,
          std::source_location location = std::source_location::current()) noexcept
        : phase(label), caller(location), address(image.data()), size(image.size()) {
        if (!enabled()) return;
        id = sequence.fetch_add(1, std::memory_order_relaxed) + 1;
        parent = current;
        current = id;
        start = clock::now();
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
    ~Scope() noexcept {
        if (!id) return;
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - start).count();
        current = parent;
        const char* file = caller.file_name();
        for (const char* p = file; *p; ++p)
            if (*p == '/' || *p == '\\') file = p + 1;
        std::fprintf(stderr, "CW_BIND_PROFILE\t%llu\t%llu\t%s\t%s\t%u\t%p\t%zu\t%lld\n",
            id, parent, phase, file, static_cast<unsigned>(caller.line()),
            const_cast<void*>(address), size, static_cast<long long>(ns));
        std::fflush(stderr);
    }
};
}

#include <utility>
#include <limits>
#include <vector>

namespace cw::server {
namespace {

constexpr std::array<std::byte, 8> image_magic{
    std::byte{'S'},
    std::byte{'E'},
    std::byte{'C'},
    std::byte{'M'},
    std::byte{'P'},
    std::byte{'V'},
    std::byte{'4'},
    std::byte{0},
};

constexpr std::uint32_t endian_marker =
    0x01020304u;

constexpr std::size_t directory_offset =
    compiled_project_header_size;

constexpr std::size_t directory_bytes =
    compiled_project_directory_count *
    compiled_project_directory_entry_size;

constexpr std::size_t first_section_offset =
    compiled_project_prefix_size;

constexpr std::size_t header_string_count_offset = 48;
constexpr std::size_t header_identity_count_offset = 56;
constexpr std::size_t header_type_count_offset = 64;
constexpr std::size_t header_object_count_offset = 72;
constexpr std::size_t header_link_count_offset = 80;
constexpr std::size_t header_assign_count_offset = 88;
constexpr std::size_t header_reserved_begin = 96;
constexpr std::size_t header_directory_crc_offset = 240;
constexpr std::size_t header_crc_offset = 248;

constexpr std::uint32_t string_core_size = 8;
constexpr std::uint32_t index_record_size = 8;
constexpr std::uint32_t identity_core_size = 12;
constexpr std::uint32_t type_record_size = 20;
constexpr std::uint32_t type_identity_size = 4;
constexpr std::uint32_t base_record_size = 8;
constexpr std::uint32_t member_record_size = 12;
constexpr std::uint32_t construction_record_size = 16;
constexpr std::uint32_t derived_record_size = 16;
constexpr std::uint32_t object_record_size = 8;
constexpr std::uint32_t object_identity_size = 4;
constexpr std::uint32_t link_record_size = 16;
constexpr std::uint32_t object_initialization_record_size = 24;
constexpr std::uint32_t endpoint_path_record_size = 16;
constexpr std::uint32_t endpoint_path_step_record_size = 16;
constexpr std::uint32_t graph_identity_record_size = 4;
constexpr std::uint32_t assign_record_size = 16;

constexpr std::uint32_t graph_location_inactive_kind = 3u;
constexpr std::uint32_t link_target_inactive_flag = 0x80000000u;
constexpr std::uint32_t link_target_state_mask = 0xc0000000u;

[[nodiscard]] constexpr std::size_t section_index(
    compiled_project_section kind) noexcept {

    const auto raw =
        static_cast<std::uint32_t>(kind);

    return raw >= 1 &&
        raw <= compiled_project_directory_count
        ? static_cast<std::size_t>(
            raw - 1)
        : compiled_project_directory_count;
}

[[nodiscard]] constexpr bool align64(
    std::uint64_t value,
    std::uint64_t& output) noexcept {

    if (value >
        (std::numeric_limits<std::uint64_t>::max)() -
            63u) {

        return false;
    }

    output =
        (value + 63u) &
        ~std::uint64_t{63u};

    return true;
}

[[nodiscard]] bool add_u64(
    std::uint64_t left,
    std::uint64_t right,
    std::uint64_t& output) noexcept {

    if (left >
        (std::numeric_limits<std::uint64_t>::max)() -
            right) {

        return false;
    }

    output = left + right;
    return true;
}

[[nodiscard]] bool multiply_u64(
    std::uint64_t left,
    std::uint64_t right,
    std::uint64_t& output) noexcept {

    if (left != 0 &&
        right >
            (std::numeric_limits<std::uint64_t>::max)() /
                left) {

        return false;
    }

    output = left * right;
    return true;
}

void write_u16(
    std::byte* target,
    std::uint16_t value) noexcept {

    if constexpr (
        std::endian::native ==
        std::endian::little) {

        std::memcpy(
            target,
            &value,
            sizeof(value));

        return;
    }

    target[0] =
        static_cast<std::byte>(
            value & 0xffu);

    target[1] =
        static_cast<std::byte>(
            (value >> 8) & 0xffu);
}

void write_u32(
    std::byte* target,
    std::uint32_t value) noexcept {

    if constexpr (
        std::endian::native ==
        std::endian::little) {

        std::memcpy(
            target,
            &value,
            sizeof(value));

        return;
    }

    target[0] =
        static_cast<std::byte>(
            value & 0xffu);

    target[1] =
        static_cast<std::byte>(
            (value >> 8) & 0xffu);

    target[2] =
        static_cast<std::byte>(
            (value >> 16) & 0xffu);

    target[3] =
        static_cast<std::byte>(
            (value >> 24) & 0xffu);
}

void write_u64(
    std::byte* target,
    std::uint64_t value) noexcept {

    if constexpr (
        std::endian::native ==
        std::endian::little) {

        std::memcpy(
            target,
            &value,
            sizeof(value));

        return;
    }

    for (std::uint32_t index = 0;
         index < 8;
         ++index) {

        target[index] =
            static_cast<std::byte>(
                (value >> (index * 8)) &
                0xffu);
    }
}

[[nodiscard]] std::uint16_t read_u16(
    const std::byte* source) noexcept {

    if constexpr (
        std::endian::native ==
        std::endian::little) {

        std::uint16_t value = 0;

        std::memcpy(
            &value,
            source,
            sizeof(value));

        return value;
    }

    return
        static_cast<std::uint16_t>(
            std::to_integer<std::uint8_t>(
                source[0])) |
        static_cast<std::uint16_t>(
            std::to_integer<std::uint8_t>(
                source[1]) << 8);
}

[[nodiscard]] std::uint32_t read_u32(
    const std::byte* source) noexcept {

    if constexpr (
        std::endian::native ==
        std::endian::little) {

        std::uint32_t value = 0;

        std::memcpy(
            &value,
            source,
            sizeof(value));

        return value;
    }

    return
        static_cast<std::uint32_t>(
            std::to_integer<std::uint8_t>(
                source[0])) |
        (static_cast<std::uint32_t>(
             std::to_integer<std::uint8_t>(
                 source[1])) << 8) |
        (static_cast<std::uint32_t>(
             std::to_integer<std::uint8_t>(
                 source[2])) << 16) |
        (static_cast<std::uint32_t>(
             std::to_integer<std::uint8_t>(
                 source[3])) << 24);
}

[[nodiscard]] std::uint64_t read_u64(
    const std::byte* source) noexcept {

    if constexpr (
        std::endian::native ==
        std::endian::little) {

        std::uint64_t value = 0;

        std::memcpy(
            &value,
            source,
            sizeof(value));

        return value;
    }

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

[[nodiscard]] bool zero_bytes(
    const std::byte* data,
    std::size_t count) noexcept {

    for (std::size_t index = 0;
         index < count;
         ++index) {

        if (data[index] !=
            std::byte{0}) {

            return false;
        }
    }

    return true;
}

[[nodiscard]] std::uint32_t string_hash(
    std::string_view value) noexcept {

    std::uint32_t hash = 2166136261u;

    for (const auto character : value) {
        hash ^=
            static_cast<std::uint8_t>(
                static_cast<unsigned char>(
                    character));

        hash *= 16777619u;
    }

    return hash == 0
        ? 1
        : hash;
}

[[nodiscard]] constexpr std::uint64_t mix64(
    std::uint64_t value) noexcept {

    value ^= value >> 30;
    value *= 0xbf58476d1ce4e5b9ULL;
    value ^= value >> 27;
    value *= 0x94d049bb133111ebULL;
    value ^= value >> 31;

    return value;
}

[[nodiscard]] std::uint64_t identity_hash(
    std::uint32_t parent,
    std::uint32_t name,
    std::uint32_t kind) noexcept {

    const auto value =
        static_cast<std::uint64_t>(
            parent) |
        (static_cast<std::uint64_t>(
             name) << 32);

    return mix64(
        value ^
        (static_cast<std::uint64_t>(
             kind) *
         0x9e3779b97f4a7c15ULL));
}

[[nodiscard]] std::uint32_t identity_fingerprint(
    std::uint64_t hash) noexcept {

    auto value =
        static_cast<std::uint32_t>(
            hash ^ (hash >> 32));

    return value == 0
        ? 1
        : value;
}

[[nodiscard]] std::uint64_t member_hash(
    type_handle type,
    string_id name) noexcept {

    const auto key =
        (static_cast<std::uint64_t>(
             type.value()) << 32) |
        name.value();

    return mix64(key);
}

[[nodiscard]] std::uint64_t derived_hash(
    type_ref child,
    derived_type_kind kind,
    std::uint64_t payload) noexcept {

    std::uint64_t hash =
        1469598103934665603ull;

    const auto mix =
        [&hash](std::uint64_t value) noexcept {
            for (std::size_t index = 0;
                 index < 8;
                 ++index) {

                hash ^=
                    static_cast<std::uint8_t>(
                        value & 0xffu);

                hash *=
                    1099511628211ull;

                value >>= 8;
            }
        };

    mix(child.value());
    mix(static_cast<std::uint8_t>(kind));
    mix(payload);

    return hash == 0
        ? 1
        : hash;
}


[[nodiscard]] std::uint64_t endpoint_path_hash(
    type_ref root_type,
    const auto& step_at,
    std::uint32_t begin,
    std::uint32_t count) noexcept {

    std::uint64_t hash =
        1469598103934665603ull;

    const auto mix =
        [&hash](std::uint64_t value) noexcept {
            for (std::size_t index = 0;
                 index < 8;
                 ++index) {

                hash ^=
                    static_cast<std::uint8_t>(
                        value & 0xffu);

                hash *=
                    1099511628211ull;

                value >>= 8;
            }
        };

    mix(root_type.value());

    for (std::uint32_t local = 0;
         local < count;
         ++local) {

        endpoint_path_step step;

        if (!step_at(
                static_cast<std::size_t>(
                    begin) +
                    local,
                step)) {

            return 0;
        }

        mix(static_cast<std::uint8_t>(
            step.kind));

        mix(step.value);
    }

    return hash == 0
        ? 1
        : hash;
}

[[nodiscard]] bool valid_endpoint_path_step_kind(
    endpoint_path_step_kind kind) noexcept {

    return kind ==
            endpoint_path_step_kind::member ||
        kind ==
            endpoint_path_step_kind::array_index || kind == endpoint_path_step_kind::base ||
            kind == endpoint_path_step_kind::dereference;
}

[[nodiscard]] std::uint64_t link_target_hash(
    object_endpoint target) noexcept {

    const auto key =
        (static_cast<std::uint64_t>(
             target.object.value()) << 32) |
        (static_cast<std::uint64_t>(
             target.member.value()) +
         1);

    return mix64(key);
}

[[nodiscard]] std::uint64_t index_capacity(
    std::uint64_t live) noexcept {

    constexpr std::uint64_t minimum = 8;

    if (live >
        (std::numeric_limits<std::uint64_t>::max)() /
            2) {

        return 0;
    }

    const auto required =
        live * 2;

    std::uint64_t capacity =
        minimum;

    while (capacity < required) {
        if (capacity >
            (std::numeric_limits<std::uint64_t>::max)() /
                2) {

            return 0;
        }

        capacity *= 2;
    }

    return capacity;
}

[[nodiscard]] std::uint64_t publish_link_index_capacity(std::uint64_t live) noexcept {
    const auto standard = index_capacity(live);
    if (standard <= 8) return standard;
    const auto smaller = standard / 2;
    return live <= smaller - smaller / 4 ? smaller : standard;
}


[[nodiscard]] bool valid_record_kind(
    graph_record_kind kind) noexcept {

    return kind ==
            graph_record_kind::struct_type ||
        kind ==
            graph_record_kind::class_type ||
        kind ==
            graph_record_kind::union_type;
}

[[nodiscard]] bool valid_member_access(
    graph_member_access access) noexcept {

    return access ==
            graph_member_access::public_access ||
        access ==
            graph_member_access::protected_access ||
        access ==
            graph_member_access::private_access;
}

[[nodiscard]] bool valid_derived_kind(
    derived_type_kind kind) noexcept {

    return kind >=
            derived_type_kind::const_qualified &&
        kind <=
            derived_type_kind::unbounded_array;
}

[[nodiscard]] std::uint32_t expected_record_size(
    compiled_project_section kind) noexcept {

    switch (kind) {
    case compiled_project_section::constructor_defaults:
        return 24;

    case compiled_project_section::string_core:
        return string_core_size;

    case compiled_project_section::string_index:
        return index_record_size;

    case compiled_project_section::string_bytes:
        return 1;

    case compiled_project_section::identity_core:
        return identity_core_size;

    case compiled_project_section::identity_index:
        return index_record_size;

    case compiled_project_section::types:
        return type_record_size;

    case compiled_project_section::type_identities:
        return type_identity_size;

    case compiled_project_section::bases:
        return base_record_size;

    case compiled_project_section::members:
        return member_record_size;

    case compiled_project_section::member_construction:
        return construction_record_size;

    case compiled_project_section::derived_types:
        return derived_record_size;

    case compiled_project_section::objects:
        return object_record_size;

    case compiled_project_section::object_identities:
        return object_identity_size;

    case compiled_project_section::object_construction:
        return construction_record_size;

    case compiled_project_section::links:
        return link_record_size;

    case compiled_project_section::object_initializations:
        return object_initialization_record_size;

    case compiled_project_section::endpoint_paths:
        return endpoint_path_record_size;

    case compiled_project_section::endpoint_path_steps:
        return endpoint_path_step_record_size;

    case compiled_project_section::graph_identity_index:
        return graph_identity_record_size;

    case compiled_project_section::assign_records:
        return assign_record_size;

    case compiled_project_section::assign_files:
        return 4;

    case compiled_project_section::assign_bytes:
    case compiled_project_section::source_paths:
        return 1;
    case compiled_project_section::source_contributions:
    case compiled_project_section::source_roots:
        return 8;
    case compiled_project_section::source_files:
        return 20;
    case compiled_project_section::source_file_indices:
        return 4;

    case compiled_project_section::derived_index:
    case compiled_project_section::link_target_index:
    case compiled_project_section::endpoint_path_index:
    case compiled_project_section::member_name_index:
    case compiled_project_section::object_initialization_target_index:
        return index_record_size;
    }

    return 0;
}

[[nodiscard]] std::uint32_t encode_graph_location(
    std::uint32_t kind,
    std::uint32_t slot) noexcept {

    if (kind == 0 ||
        kind > 2 ||
        slot == 0 ||
        slot > type_ref::maximum_payload) {

        return 0;
    }

    return
        (kind << 30) |
        slot;
}

[[nodiscard]] std::uint32_t graph_location_kind(
    std::uint32_t value) noexcept {

    return value >> 30;
}

[[nodiscard]] std::uint32_t graph_location_slot(
    std::uint32_t value) noexcept {

    return value &
        type_ref::maximum_payload;
}

}

const compiled_project_view::section_view&
compiled_project_view::section(
    compiled_project_section kind) const noexcept {

    static const section_view empty{};

    const auto index =
        section_index(kind);

    return index <
        compiled_project_directory_count
        ? sections[index]
        : empty;
}

std::span<const std::byte>
compiled_project_view::section_bytes(
    compiled_project_section kind) const noexcept {

    const auto& value =
        section(kind);

    std::uint64_t byte_count = 0;

    if (value.data == nullptr ||
        !multiply_u64(
            value.count,
            value.record_size,
            byte_count) ||
        byte_count >
            (std::numeric_limits<std::size_t>::max)()) {

        return {};
    }

    return {
        value.data,
        static_cast<std::size_t>(
            byte_count),
    };
}

void compiled_project_view::reset() noexcept {
    shared_link_index = {};

    bytes = {};

    for (auto& value : sections) {
        value = {};
    }

    string_count_value = 0;
    identity_count_value = 0;
    type_count_value = 0;
    object_count_value = 0;
    link_count_value = 0;
    live_type_count_value = 0;
    live_object_count_value = 0;
    live_link_count_value = 0;
    assign_count_value = 0;
}


void compiled_project_view::attach(
    std::span<const std::byte> image, std::source_location caller) noexcept {
    cw_bind_lifetime_profile::Scope profile_scope("attach", image, caller);
    shared_link_index = {};
    if (image.size() >= 12 && read_u32(image.data() + 8) == compiled_project_shared_format_version) {
        (void)bind(image);
        return;
    }

    bytes = image;

    for (std::size_t index = 0;
         index < compiled_project_directory_count;
         ++index) {

        const auto* entry =
            image.data() +
            directory_offset +
            index *
                compiled_project_directory_entry_size;

        const auto offset =
            read_u64(
                entry + 8);

        sections[index] = {
            image.data() +
                static_cast<std::size_t>(
                    offset),
            read_u64(
                entry + 16),
            read_u32(
                entry + 4),
            read_u64(
                entry + 24),
        };
    }

    string_count_value =
        static_cast<std::size_t>(
            read_u64(
                image.data() +
                header_string_count_offset));

    identity_count_value =
        static_cast<std::size_t>(
            read_u64(
                image.data() +
                header_identity_count_offset));

    type_count_value =
        static_cast<std::size_t>(
            section(
                compiled_project_section::
                    types).count);

    object_count_value =
        static_cast<std::size_t>(
            section(
                compiled_project_section::
                    objects).count);

    link_count_value =
        static_cast<std::size_t>(
            section(
                compiled_project_section::
                    links).count);

    live_type_count_value =
        static_cast<std::size_t>(
            read_u64(
                image.data() +
                header_type_count_offset));

    live_object_count_value =
        static_cast<std::size_t>(
            read_u64(
                image.data() +
                header_object_count_offset));

    live_link_count_value =
        static_cast<std::size_t>(
            read_u64(
                image.data() +
                header_link_count_offset));

    assign_count_value =
        static_cast<std::size_t>(
            read_u64(
                image.data() +
                header_assign_count_offset));
}

compiled_project_image_result
compiled_project_view::bind(
    std::span<const std::byte> image, std::source_location caller) noexcept {
    cw_bind_lifetime_profile::Scope profile_scope("bind", image, caller);

    reset();

    if (image.size() <
        first_section_offset) {

        return compiled_project_image_result::
            invalid_image;
    }

    if (!std::equal(
            image_magic.begin(),
            image_magic.end(),
            image.begin())) {

        return compiled_project_image_result::
            invalid_image;
    }

    const bool shared = read_u32(image.data() + 8) == compiled_project_shared_format_version;
    if ((!shared && read_u32(image.data() + 8) != compiled_project_format_version) ||
        read_u32(
            image.data() + 12) !=
            endian_marker ||
        read_u32(
            image.data() + 16) !=
            compiled_project_header_size ||
        read_u32(
            image.data() + 20) !=
            compiled_project_directory_count ||
        read_u32(
            image.data() + 24) !=
            compiled_project_directory_entry_size ||
        read_u32(
            image.data() + 28) != 0 ||
        read_u64(
            image.data() + 32) !=
            directory_offset ||
        read_u64(
            image.data() + 40) !=
            image.size()) {

        return compiled_project_image_result::
            invalid_image;
    }

    if (!zero_bytes(
            image.data() +
                header_reserved_begin,
            header_directory_crc_offset -
                header_reserved_begin)) {

        return compiled_project_image_result::
            invalid_image;
    }

    std::array<
        std::byte,
        compiled_project_header_size>
        header{};

    std::memcpy(
        header.data(),
        image.data(),
        header.size());

    const auto stored_header_crc =
        read_u64(
            header.data() +
                header_crc_offset);

    write_u64(
        header.data() +
            header_crc_offset,
        0);

    if (persistence_crc64(
            header) !=
        stored_header_crc) {

        return compiled_project_image_result::
            invalid_image;
    }

    const auto directory_span =
        image.subspan(
            directory_offset,
            directory_bytes);

    if (persistence_crc64(
            directory_span) !=
        read_u64(
            image.data() +
                header_directory_crc_offset)) {

        return compiled_project_image_result::
            invalid_image;
    }

    section_view candidate[
        compiled_project_directory_count]{};

    std::uint64_t previous_end =
        first_section_offset;

    for (std::size_t index = 0;
         index <
            compiled_project_directory_count;
         ++index) {

        const auto* entry =
            image.data() +
            directory_offset +
            index *
                compiled_project_directory_entry_size;

        const auto raw_kind =
            read_u32(entry);

        const auto kind =
            static_cast<
                compiled_project_section>(
                    raw_kind);

        const auto record_size =
            read_u32(
                entry + 4);

        const auto section_offset =
            read_u64(
                entry + 8);

        const auto count =
            read_u64(
                entry + 16);

        const auto section_crc =
            read_u64(
                entry + 24);

        std::uint64_t aligned_offset = 0;

        if (!align64(
                previous_end,
                aligned_offset) ||
            raw_kind != index + 1 ||
            record_size !=
                expected_record_size(kind) ||
            section_offset !=
                aligned_offset ||
            (section_offset & 63u) != 0 ||
            section_offset >
                image.size()) {

            return compiled_project_image_result::
                invalid_image;
        }

        if (section_offset >
                previous_end &&
            !zero_bytes(
                image.data() +
                    static_cast<std::size_t>(
                        previous_end),
                static_cast<std::size_t>(
                    section_offset -
                    previous_end))) {

            return compiled_project_image_result::
                invalid_image;
        }

        std::uint64_t byte_count = 0;
        std::uint64_t end = 0;

        if (!multiply_u64(
                count,
                record_size,
                byte_count) ||
            !add_u64(
                section_offset,
                byte_count,
                end) ||
            end >
                image.size()) {

            return compiled_project_image_result::
                invalid_image;
        }

        candidate[index] = {
            image.data() +
                static_cast<std::size_t>(
                    section_offset),
            count,
            record_size,
            section_crc,
        };

        previous_end = end;
    }

    if (previous_end !=
        image.size()) {

        return compiled_project_image_result::
            invalid_image;
    }

    const auto string_count =
        read_u64(
            image.data() +
                header_string_count_offset);

    const auto identity_count =
        read_u64(
            image.data() +
                header_identity_count_offset);

    const auto type_count =
        read_u64(
            image.data() +
                header_type_count_offset);

    const auto object_count =
        read_u64(
            image.data() +
                header_object_count_offset);

    const auto link_count =
        read_u64(
            image.data() +
                header_link_count_offset);

    const auto assign_count =
        read_u64(
            image.data() +
                header_assign_count_offset);

    if (string_count >
            (std::numeric_limits<std::size_t>::max)() ||
        identity_count >
            (std::numeric_limits<std::size_t>::max)() ||
        type_count >
            (std::numeric_limits<std::size_t>::max)() ||
        object_count >
            (std::numeric_limits<std::size_t>::max)() ||
        link_count >
            (std::numeric_limits<std::size_t>::max)() ||
        assign_count >
            (std::numeric_limits<std::size_t>::max)()) {

        return compiled_project_image_result::
            invalid_image;
    }

    const auto& string_core =
        candidate[
            section_index(
                compiled_project_section::
                    string_core)];

    const auto& string_index =
        candidate[
            section_index(
                compiled_project_section::
                    string_index)];

    const auto& string_bytes =
        candidate[
            section_index(
                compiled_project_section::
                    string_bytes)];

    const auto& identity_core =
        candidate[
            section_index(
                compiled_project_section::
                    identity_core)];

    const auto& identity_index =
        candidate[
            section_index(
                compiled_project_section::
                    identity_index)];

    const auto& types =
        candidate[
            section_index(
                compiled_project_section::
                    types)];

    const auto& type_identities =
        candidate[
            section_index(
                compiled_project_section::
                    type_identities)];

    const auto& bases =
        candidate[
            section_index(
                compiled_project_section::
                    bases)];

    const auto& members =
        candidate[
            section_index(
                compiled_project_section::
                    members)];

    const auto& construction =
        candidate[
            section_index(
                compiled_project_section::
                    member_construction)];

    const auto& member_name_index =
        candidate[
            section_index(
                compiled_project_section::
                    member_name_index)];

    const auto& derived_types =
        candidate[
            section_index(
                compiled_project_section::
                    derived_types)];

    const auto& derived_index =
        candidate[
            section_index(
                compiled_project_section::
                    derived_index)];

    const auto& objects =
        candidate[
            section_index(
                compiled_project_section::
                    objects)];

    const auto& object_identities =
        candidate[
            section_index(
                compiled_project_section::
                    object_identities)];

    const auto& object_construction =
        candidate[
            section_index(
                compiled_project_section::
                    object_construction)];

    const auto& links =
        candidate[
            section_index(
                compiled_project_section::
                    links)];

    const auto& object_initializations =
        candidate[
            section_index(
                compiled_project_section::
                    object_initializations)];

    const auto& object_initialization_target_index =
        candidate[
            section_index(
                compiled_project_section::
                    object_initialization_target_index)];

    const auto& link_target_index =
        candidate[
            section_index(
                compiled_project_section::
                    link_target_index)];

    const auto& endpoint_paths =
        candidate[
            section_index(
                compiled_project_section::
                    endpoint_paths)];

    const auto& endpoint_path_steps =
        candidate[
            section_index(
                compiled_project_section::
                    endpoint_path_steps)];

    const auto& endpoint_path_index =
        candidate[
            section_index(
                compiled_project_section::
                    endpoint_path_index)];

    const auto& graph_identity =
        candidate[
            section_index(
                compiled_project_section::
                    graph_identity_index)];

    const auto& assign_records =
        candidate[
            section_index(
                compiled_project_section::
                    assign_records)];

    const auto& assign_bytes =
        candidate[
            section_index(
                compiled_project_section::
                    assign_bytes)];

    const auto& assign_files =
        candidate[
            section_index(
                compiled_project_section::
                    assign_files)];

    const auto expected_string_index_count =
        index_capacity(
            string_count);

    const auto expected_identity_index_count =
        index_capacity(
            identity_count > 0
                ? identity_count - 1
                : 0);

    const auto expected_member_index_count =
        index_capacity(
            members.count);

    const auto expected_derived_index_count =
        index_capacity(
            derived_types.count);

    const auto expected_link_target_index_count =
        index_capacity(
            links.count);

    const auto expected_initialization_target_index_count =
        index_capacity(
            object_initializations.count);

    const auto expected_endpoint_path_index_count =
        index_capacity(
            endpoint_paths.count);

    if (string_count >
            (std::numeric_limits<std::uint32_t>::max)() ||
        identity_count == 0 ||
        identity_count >
            identity_ref::maximum_slot ||
        type_count >
            type_handle::maximum_slot ||
        object_count >
            object_handle::maximum_slot ||
        link_count >
            (std::numeric_limits<std::uint32_t>::max)() ||
        object_initializations.count >
            (std::numeric_limits<std::uint32_t>::max)() ||
        assign_count >
            (std::numeric_limits<std::uint32_t>::max)() ||
        string_bytes.count >
            (std::numeric_limits<std::uint32_t>::max)() ||
        members.count >
            (std::numeric_limits<std::uint32_t>::max)() ||
        derived_types.count >
            type_ref::maximum_payload ||
        assign_bytes.count >
            (std::numeric_limits<std::uint32_t>::max)() ||
        expected_string_index_count == 0 ||
        expected_identity_index_count == 0 ||
        expected_member_index_count == 0 ||
        expected_derived_index_count == 0 ||
        expected_link_target_index_count == 0 ||
        expected_initialization_target_index_count == 0 ||
        expected_endpoint_path_index_count == 0 ||
        endpoint_paths.count >
            endpoint_path_handle::maximum_slot ||
        endpoint_path_steps.count >
            (std::numeric_limits<std::uint32_t>::max)() ||
        string_core.count !=
            string_count ||
        string_index.count !=
            expected_string_index_count ||
        identity_core.count !=
            identity_count ||
        identity_index.count !=
            expected_identity_index_count ||
        type_count >
            types.count ||
        type_identities.count !=
            types.count ||
        bases.count >
            (std::numeric_limits<std::uint32_t>::max)() ||
        members.count !=
            construction.count ||
        member_name_index.count !=
            expected_member_index_count ||
        derived_index.count !=
            expected_derived_index_count ||
        object_count >
            objects.count ||
        object_identities.count !=
            objects.count ||
        object_construction.count !=
            objects.count ||
        object_construction.count >
            graph_object_construction_slot_mask ||
        link_count >
            links.count ||
        (!shared && link_target_index.count != expected_link_target_index_count &&
         link_target_index.count != publish_link_index_capacity(links.count)) ||
        (shared && (type_count != types.count || object_count != objects.count || link_count != links.count)) ||
        object_initialization_target_index.count !=
            expected_initialization_target_index_count ||
        endpoint_path_index.count !=
            expected_endpoint_path_index_count ||
        graph_identity.count !=
            identity_count + 1 ||
        assign_records.count !=
            assign_count ||
        assign_files.count !=
            assign_count) {

        return compiled_project_image_result::
            invalid_image;
    }

    if (shared && shared_link_index_experiment::touch_enabled()) {
        cw_bind_lifetime_profile::Scope touch_scope("shared_touch", image);
        shared_link_index_experiment::touch_pages({link_target_index.data,
            static_cast<std::size_t>(link_target_index.count * index_record_size)});
        shared_link_index_experiment::touch_pages({links.data,
            static_cast<std::size_t>(links.count * link_record_size)});
    }
    shared_link_index_experiment::View shared_view;
    if (shared && ![&]() noexcept {
        cw_bind_lifetime_profile::Scope phase_scope("shared_structure", image);
        return shared_view.bind({link_target_index.data,
            static_cast<std::size_t>(link_target_index.count * index_record_size)},
            objects.count, links.count, link_count);
    }())
        return compiled_project_image_result::invalid_image;
    // Structural bind alone does not prove that each instance slot owns
    // the exact persisted target. Reject before exposing any view state.
    if (shared && ![&]() noexcept {
        cw_bind_lifetime_profile::Scope phase_scope("shared_targets", image);
        return shared_view.validate_targets(
            {object_identities.data, static_cast<std::size_t>(object_identities.count * 4)},
            {graph_identity.data, static_cast<std::size_t>(graph_identity.count * graph_identity_record_size)},
            {links.data, static_cast<std::size_t>(links.count * link_record_size)});
    }())
        return compiled_project_image_result::invalid_image;

    const auto source_count =
        candidate[section_index(compiled_project_section::source_files)].count;
    const auto contribution_count =
        candidate[section_index(compiled_project_section::source_contributions)].count;
    if (source_count > UINT32_MAX || contribution_count > UINT32_MAX ||
        candidate[section_index(compiled_project_section::source_roots)].count != source_count ||
        candidate[section_index(compiled_project_section::source_file_indices)].count !=
            contribution_count ||
        candidate[section_index(compiled_project_section::source_paths)].count > UINT32_MAX)
        return compiled_project_image_result::invalid_image;

    for (std::size_t index = 0;
         index <
            compiled_project_directory_count;
         ++index) {

        sections[index] =
            candidate[index];
    }

    bytes = image;
    shared_link_index = shared_view;

    string_count_value =
        static_cast<std::size_t>(
            string_count);

    identity_count_value =
        static_cast<std::size_t>(
            identity_count);

    type_count_value =
        static_cast<std::size_t>(
            types.count);

    object_count_value =
        static_cast<std::size_t>(
            objects.count);

    link_count_value =
        static_cast<std::size_t>(
            links.count);

    live_type_count_value =
        static_cast<std::size_t>(
            type_count);

    live_object_count_value =
        static_cast<std::size_t>(
            object_count);

    live_link_count_value =
        static_cast<std::size_t>(
            link_count);

    assign_count_value =
        static_cast<std::size_t>(
            assign_count);

    return compiled_project_image_result::
        success;
}

string_id compiled_project_view::string_from_raw(
    std::uint32_t value) const noexcept {

    return value != 0 &&
        value <= string_count_value
        ? string_id{value}
        : string_id{};
}

identity_ref
compiled_project_view::identity_from_raw(
    std::uint32_t value) const noexcept {

    const auto slot =
        value &
        identity_ref::slot_mask;

    if (slot == 0 ||
        slot > identity_count_value) {

        return {};
    }

    const auto& values =
        section(
            compiled_project_section::
                identity_core);

    const auto* record =
        values.data +
        static_cast<std::size_t>(
            slot - 1) *
            identity_core_size;

    return read_u32(record) ==
        value
        ? identity_ref{value}
        : identity_ref{};
}

type_handle compiled_project_view::type_from_raw(
    std::uint32_t value) const noexcept {

    return value != 0 &&
        value <= type_count_value
        ? type_handle{value}
        : type_handle{};
}

object_handle
compiled_project_view::object_from_raw(
    std::uint32_t value) const noexcept {

    return value != 0 &&
        value <= object_count_value
        ? object_handle{value}
        : object_handle{};
}

link_handle compiled_project_view::link_from_raw(
    std::uint32_t value) const noexcept {

    return value != 0 &&
        value <= link_count_value
        ? link_handle{value}
        : link_handle{};
}

member_index compiled_project_view::member_from_raw(
    std::uint32_t value) const noexcept {

    return member_index{value};
}

type_ref compiled_project_view::type_ref_from_raw(
    std::uint32_t value) const noexcept {

    const auto kind =
        static_cast<type_ref_kind>(
            value >> 30);

    const auto payload =
        value &
        type_ref::maximum_payload;

    if (payload == 0) {
        return {};
    }

    switch (kind) {
    case type_ref_kind::intrinsic:
        if (payload >
            static_cast<std::uint32_t>(
                intrinsic_type::nullptr_type)) {
            return {};
        }
        break;

    case type_ref_kind::named: {
        const auto identity =
            identity_ref::make(
                payload,
                identity_kind::type);

        if (!identity_valid(
                identity) ||
            !find_type(
                identity)) {

            return {};
        }
        break;
    }

    case type_ref_kind::derived:
        if (payload >
            section(
                compiled_project_section::
                    derived_types).count) {
            return {};
        }
        break;

    case type_ref_kind::invalid:
        return {};
    }

    return type_ref{value};
}

std::size_t
compiled_project_view::string_byte_size() const noexcept {

    return static_cast<std::size_t>(
        section(
            compiled_project_section::
                string_bytes).count);
}

std::uint32_t compiled_project_view::format_version() const noexcept {
    return bytes.size() >= 12 ? read_u32(bytes.data() + 8) : 0;
}

std::string_view compiled_project_view::string(
    string_id id) const noexcept {

    if (!id ||
        id.value() >
            string_count_value) {

        return {};
    }

    const auto& core =
        section(
            compiled_project_section::
                string_core);

    const auto& data =
        section(
            compiled_project_section::
                string_bytes);

    const auto* record =
        core.data +
        static_cast<std::size_t>(
            id.value() - 1) *
            string_core_size;

    const auto offset =
        read_u32(record);

    const auto length =
        read_u32(
            record + 4);

    if (length == 0 ||
        offset >
            data.count ||
        length >
            data.count -
                offset) {

        return {};
    }

    return {
        reinterpret_cast<const char*>(
            data.data + offset),
        length,
    };
}

string_id compiled_project_view::find_string(
    std::string_view value) const noexcept {

    if (value.empty()) {
        return {};
    }

    const auto& index =
        section(
            compiled_project_section::
                string_index);

    if (index.count == 0 ||
        (index.count &
            (index.count - 1)) != 0) {

        return {};
    }

    const auto hash =
        string_hash(value);

    const auto mask =
        index.count - 1;

    auto position =
        static_cast<std::uint64_t>(
            hash) &
        mask;

    for (std::uint64_t probe = 0;
         probe < index.count;
         ++probe) {

        const auto* slot =
            index.data +
            static_cast<std::size_t>(
                position) *
                index_record_size;

        const auto fingerprint =
            read_u32(slot);

        const auto raw =
            read_u32(
                slot + 4);

        if (raw == 0) {
            return {};
        }

        if (fingerprint == hash) {
            const auto id =
                string_from_raw(raw);

            if (id &&
                string(id) == value) {

                return id;
            }
        }

        position =
            (position + 1) &
            mask;
    }

    return {};
}

identity_ref
compiled_project_view::identity_root() const noexcept {

    return identity_from_raw(1);
}

identity_ref
compiled_project_view::identity_at_slot(
    std::uint32_t slot) const noexcept {

    if (slot == 0 ||
        slot > identity_count_value) {

        return {};
    }

    const auto& core =
        section(
            compiled_project_section::
                identity_core);

    const auto* record =
        core.data +
        static_cast<std::size_t>(
            slot - 1) *
            identity_core_size;

    return identity_from_raw(
        read_u32(record));
}

bool compiled_project_view::identity_valid(
    identity_ref identity) const noexcept {

    return static_cast<bool>(
        identity_from_raw(
            identity.value()));
}

identity_ref
compiled_project_view::identity_parent(
    identity_ref identity) const noexcept {

    const auto valid =
        identity_from_raw(
            identity.value());

    if (!valid ||
        valid.slot() == 1) {

        return {};
    }

    const auto& core =
        section(
            compiled_project_section::
                identity_core);

    const auto* record =
        core.data +
        static_cast<std::size_t>(
            valid.slot() - 1) *
            identity_core_size;

    return identity_from_raw(
        read_u32(
            record + 4));
}

string_id compiled_project_view::identity_name(
    identity_ref identity) const noexcept {

    const auto valid =
        identity_from_raw(
            identity.value());

    if (!valid ||
        valid.slot() == 1) {

        return {};
    }

    const auto& core =
        section(
            compiled_project_section::
                identity_core);

    const auto* record =
        core.data +
        static_cast<std::size_t>(
            valid.slot() - 1) *
            identity_core_size;

    return string_from_raw(
        read_u32(
            record + 8));
}

identity_ref compiled_project_view::find_identity(
    identity_ref parent,
    string_id name,
    identity_kind kind) const noexcept {

    if (!identity_valid(parent) ||
        !string_from_raw(
            name.value()) ||
        kind ==
            identity_kind::root) {

        return {};
    }

    const auto& index =
        section(
            compiled_project_section::
                identity_index);

    if (index.count == 0 ||
        (index.count &
            (index.count - 1)) != 0) {

        return {};
    }

    const auto hash =
        identity_hash(
            parent.value(),
            name.value(),
            static_cast<std::uint32_t>(
                kind));

    const auto fingerprint =
        identity_fingerprint(hash);

    const auto mask =
        index.count - 1;

    auto position =
        hash &
        mask;

    for (std::uint64_t probe = 0;
         probe < index.count;
         ++probe) {

        const auto* slot =
            index.data +
            static_cast<std::size_t>(
                position) *
                index_record_size;

        const auto slot_fingerprint =
            read_u32(slot);

        const auto raw =
            read_u32(
                slot + 4);

        if (raw == 0) {
            return {};
        }

        if (slot_fingerprint ==
            fingerprint) {

            const auto identity =
                identity_from_raw(raw);

            if (identity &&
                identity.kind() == kind &&
                identity_parent(identity) ==
                    parent &&
                identity_name(identity) ==
                    name) {

                return identity;
            }
        }

        position =
            (position + 1) &
            mask;
    }

    return {};
}

type_handle compiled_project_view::type_at(
    std::size_t index) const noexcept {

    if (index >=
        type_count_value) {

        return {};
    }

    const type_handle handle{
        static_cast<std::uint32_t>(
            index + 1)};

    return type_slot_live(
        handle)
        ? handle
        : type_handle{};
}

bool compiled_project_view::type_slot_live(
    type_handle handle) const noexcept {

    if (!handle ||
        handle.value() >
            type_count_value) {

        return false;
    }

    const auto identity_value =
        identity(handle);

    if (!identity_value ||
        identity_value.kind() !=
            identity_kind::type) {

        return false;
    }

    const auto& values =
        section(
            compiled_project_section::
                graph_identity_index);

    const auto location =
        read_u32(
            values.data +
            static_cast<std::size_t>(
                identity_value.slot()) *
                graph_identity_record_size);

    return graph_location_kind(
               location) == 1 &&
        graph_location_slot(
            location) ==
            handle.value();
}

bool compiled_project_view::type_raw(
    type_handle handle,
    type_entry& output) const noexcept {

    output = {};

    if (!handle ||
        handle.value() >
            type_count_value) {

        return false;
    }

    const auto& values =
        section(
            compiled_project_section::
                types);

    const auto* record =
        values.data +
        static_cast<std::size_t>(
            handle.value() - 1) *
            type_record_size;

    output.members.begin =
        read_u32(record);

    output.members.count =
        read_u32(
            record + 4);

    output.bases.begin =
        read_u32(
            record + 8);

    output.bases.count =
        read_u32(
            record + 12);

    output.kind =
        static_cast<graph_type_kind>(
            std::to_integer<std::uint8_t>(
                record[16]));

    output.record_kind =
        static_cast<graph_record_kind>(
            std::to_integer<std::uint8_t>(
                record[17]));

    output.flags =
        read_u16(
            record + 18);

    return true;
}

bool compiled_project_view::type(
    type_handle handle,
    type_entry& output) const noexcept {

    return type_slot_live(
               handle) &&
        type_raw(
            handle,
            output);
}

identity_ref compiled_project_view::identity(
    type_handle handle) const noexcept {

    if (!handle ||
        handle.value() >
            type_count_value) {

        return {};
    }

    const auto& values =
        section(
            compiled_project_section::
                type_identities);

    const auto* record =
        values.data +
        static_cast<std::size_t>(
            handle.value() - 1) *
            type_identity_size;

    return identity_from_raw(
        read_u32(record));
}

bool compiled_project_view::base_at(
    std::size_t index,
    base_record& output) const noexcept {

    output = {};

    const auto& values =
        section(
            compiled_project_section::
                bases);

    if (index >=
        values.count) {

        return false;
    }

    const auto* record =
        values.data +
        index *
            base_record_size;

    output.type =
        identity_from_raw(
            read_u32(record));

    output.access =
        static_cast<graph_member_access>(
            std::to_integer<std::uint8_t>(
                record[4]));

    output.flags =
        std::to_integer<std::uint8_t>(
            record[5]);

    output.reserved =
        read_u16(
            record + 6);

    return
        output.type &&
        output.type.kind() ==
            identity_kind::type &&
        find_type(
            output.type) &&
        valid_member_access(
            output.access) &&
        (output.flags &
            ~graph_base_flag_mask) == 0 &&
        output.reserved == 0;
}

type_handle compiled_project_view::type_location(
    identity_ref identity_value) const noexcept {

    if (!identity_valid(
            identity_value) ||
        identity_value.kind() !=
            identity_kind::type ||
        identity_value.slot() >
            identity_count_value) {

        return {};
    }

    const auto& values =
        section(
            compiled_project_section::
                graph_identity_index);

    const auto location =
        read_u32(
            values.data +
            static_cast<std::size_t>(
                identity_value.slot()) *
                graph_identity_record_size);

    if (graph_location_kind(
            location) != 1) {

        return {};
    }

    const auto handle =
        type_from_raw(
            graph_location_slot(
                location));

    return handle &&
        identity(handle) ==
            identity_value
        ? handle
        : type_handle{};
}

type_handle compiled_project_view::type_location(
    type_ref type_value) const noexcept {

    if (!type_value ||
        type_value.kind() !=
            type_ref_kind::named) {

        return {};
    }

    return type_location(
        identity_ref::make(
            type_value.payload(),
            identity_kind::type));
}

type_handle compiled_project_view::find_type(
    identity_ref identity_value) const noexcept {

    return type_location(
        identity_value);
}

type_handle compiled_project_view::find_type_lineage(
    identity_ref identity_value) const noexcept {

    if (!identity_valid(
            identity_value) ||
        identity_value.kind() !=
            identity_kind::type ||
        identity_value.slot() >
            identity_count_value) {

        return {};
    }

    const auto& values =
        section(
            compiled_project_section::
                graph_identity_index);

    const auto location =
        read_u32(
            values.data +
            static_cast<std::size_t>(
                identity_value.slot()) *
                graph_identity_record_size);

    const auto kind =
        graph_location_kind(
            location);

    if (kind != 1 &&
        kind !=
            graph_location_inactive_kind) {

        return {};
    }

    const auto handle =
        type_from_raw(
            graph_location_slot(
                location));

    return handle &&
        identity(handle) ==
            identity_value
        ? handle
        : type_handle{};
}

bool compiled_project_view::member(
    type_handle type_value,
    member_index member_value,
    member_record& output) const noexcept {

    output = {};

    type_entry type_record;

    if (!type(
            type_value,
            type_record) ||
        !type_record.defined() ||
        !member_value ||
        member_value.value() >=
            type_record.members.count) {

        return false;
    }

    const auto global =
        static_cast<std::uint64_t>(
            type_record.members.begin) +
        member_value.value();

    return member_at(static_cast<std::size_t>(global), output);
}

bool compiled_project_view::member(
    type_handle type_value,
    std::uint32_t local_member,
    member_record& output) const noexcept {

    return member(
        type_value,
        member_from_raw(
            local_member),
        output);
}

bool compiled_project_view::member_at(
    std::size_t index,
    member_record& output) const noexcept {

    output = {};

    const auto& values =
        section(
            compiled_project_section::
                members);

    if (index >=
        values.count) {

        return false;
    }

    const auto* record =
        values.data +
        index *
            member_record_size;

    output.name =
        string_from_raw(
            read_u32(record));

    output.type =
        type_ref_from_raw(
            read_u32(
                record + 4));

    output.access =
        static_cast<graph_member_access>(
            std::to_integer<std::uint8_t>(
                record[8]));

    for (std::size_t byte = 0; byte < 3; ++byte)
        output.reserved[byte] = std::to_integer<std::uint8_t>(record[9 + byte]);
    return output.name && output.type && valid_member_access(output.access);
}

bool compiled_project_view::construction_at(
    std::size_t index,
    construction_value& output) const noexcept {

    output = {};

    const auto& values =
        section(
            compiled_project_section::
                member_construction);

    if (index >=
        values.count) {

        return false;
    }

    const auto* record =
        values.data +
        index *
            construction_record_size;

    output.low =
        read_u32(record);

    output.high =
        read_u32(
            record + 4);

    output.operand =
        read_u32(
            record + 8);

    output.kind =
        static_cast<construction_kind>(
            read_u32(
                record + 12));

    return valid_construction(output);
}

bool compiled_project_view::construction(
    type_handle type_value,
    member_index member_value,
    construction_value& output) const noexcept {

    output = {};

    type_entry type_record;

    if (!type(
            type_value,
            type_record) ||
        !type_record.defined() ||
        !member_value ||
        member_value.value() >=
            type_record.members.count) {

        return false;
    }

    const auto global =
        static_cast<std::size_t>(
            type_record.members.begin) +
        member_value.value();

    return construction_at(
        global,
        output);
}

bool compiled_project_view::construction(
    type_handle type_value,
    std::uint32_t local_member,
    construction_value& output) const noexcept {

    return construction(
        type_value,
        member_from_raw(
            local_member),
        output);
}

member_index compiled_project_view::find_member(
    type_handle type_value,
    string_id name) const noexcept {

    if (!string_from_raw(
            name.value())) {

        return {};
    }

    type_entry type_record;

    if (!type(
            type_value,
            type_record) ||
        !type_record.defined()) {

        return {};
    }

    const auto& index =
        section(
            compiled_project_section::
                member_name_index);

    if (index.count == 0 ||
        (index.count &
            (index.count - 1)) != 0) {

        return {};
    }

    const auto hash =
        member_hash(
            type_value,
            name);

    const auto fingerprint =
        identity_fingerprint(
            hash);

    const auto mask =
        index.count - 1;

    auto position =
        hash &
        mask;

    const auto member_begin =
        static_cast<std::uint64_t>(
            type_record.members.begin);

    const auto member_end =
        member_begin +
        type_record.members.count;

    for (std::uint64_t probe = 0;
         probe < index.count;
         ++probe) {

        const auto* slot =
            index.data +
            static_cast<std::size_t>(
                position) *
                index_record_size;

        const auto raw =
            read_u32(
                slot + 4);

        if (raw == 0) {
            return {};
        }

        if (read_u32(slot) ==
            fingerprint) {

            const auto global =
                static_cast<std::uint64_t>(
                    raw - 1);

            member_record value;

            if (global >=
                    member_begin &&
                global <
                    member_end &&
                member_at(
                    static_cast<std::size_t>(
                        global),
                    value) &&
                value.name ==
                    name) {

                return member_from_raw(
                    static_cast<std::uint32_t>(
                        global -
                        member_begin));
            }
        }

        position =
            (position + 1) &
            mask;
    }

    return {};
}

bool compiled_project_view::named(
    type_ref type,
    type_handle& output) const noexcept {

    output = {};

    if (!type ||
        type.kind() !=
            type_ref_kind::named) {

        return false;
    }

    output =
        find_type(
            identity_ref::make(
                type.payload(),
                identity_kind::type));

    return static_cast<bool>(
        output);
}

bool compiled_project_view::derived(
    type_ref type,
    derived_type_record& output) const noexcept {

    output = {};

    if (!type ||
        type.kind() !=
            type_ref_kind::derived) {

        return false;
    }

    const auto& values =
        section(
            compiled_project_section::
                derived_types);

    if (type.payload() == 0 ||
        type.payload() >
            values.count) {

        return false;
    }

    const auto* record =
        values.data +
        static_cast<std::size_t>(
            type.payload() - 1) *
            derived_record_size;

    output.payload =
        read_u64(record);

    output.child =
        type_ref_from_raw(
            read_u32(
                record + 8));

    output.kind =
        static_cast<derived_type_kind>(
            std::to_integer<std::uint8_t>(
                record[12]));

    return output.child &&
        valid_derived_kind(
            output.kind) &&
        zero_bytes(
            record + 13,
            3);
}


type_ref compiled_project_view::find_derived(
    type_ref child,
    derived_type_kind kind,
    std::uint64_t payload) const noexcept {

    if (!type_ref_from_raw(
            child.value()) ||
        !valid_derived_kind(kind)) {

        return {};
    }

    const auto& index =
        section(
            compiled_project_section::
                derived_index);

    if (index.count == 0 ||
        (index.count &
            (index.count - 1)) != 0) {

        return {};
    }

    const auto hash =
        derived_hash(
            child,
            kind,
            payload);

    const auto fingerprint =
        identity_fingerprint(hash);

    const auto mask =
        index.count - 1;

    auto position =
        hash &
        mask;

    for (std::uint64_t probe = 0;
         probe < index.count;
         ++probe) {

        const auto* slot =
            index.data +
            static_cast<std::size_t>(
                position) *
                index_record_size;

        const auto raw =
            read_u32(
                slot + 4);

        if (raw == 0) {
            return {};
        }

        if (read_u32(slot) ==
            fingerprint) {

            const auto candidate =
                type_ref_from_raw(raw);

            derived_type_record record;

            if (candidate.kind() ==
                    type_ref_kind::derived &&
                derived(
                    candidate,
                    record) &&
                record.child == child &&
                record.kind == kind &&
                record.payload == payload) {

                return candidate;
            }
        }

        position =
            (position + 1) &
            mask;
    }

    return {};
}

object_handle compiled_project_view::object_at(
    std::size_t index) const noexcept {

    if (index >=
        object_count_value) {

        return {};
    }

    const object_handle handle{
        static_cast<std::uint32_t>(
            index + 1)};

    return object_slot_live(
        handle)
        ? handle
        : object_handle{};
}

bool compiled_project_view::object_slot_live(
    object_handle handle) const noexcept {

    if (!handle ||
        handle.value() >
            object_count_value) {

        return false;
    }

    const auto identity_value =
        identity(handle);

    if (!identity_value ||
        identity_value.kind() !=
            identity_kind::object) {

        return false;
    }

    const auto& values =
        section(
            compiled_project_section::
                graph_identity_index);

    const auto location =
        read_u32(
            values.data +
            static_cast<std::size_t>(
                identity_value.slot()) *
                graph_identity_record_size);

    return graph_location_kind(
               location) == 2 &&
        graph_location_slot(
            location) ==
            handle.value();
}

bool compiled_project_view::object_raw(
    object_handle handle,
    object_entry& output) const noexcept {

    output = {};

    if (!handle ||
        handle.value() >
            object_count_value) {

        return false;
    }

    const auto& values =
        section(
            compiled_project_section::
                objects);

    const auto* record =
        values.data +
        static_cast<std::size_t>(
            handle.value() - 1) *
            object_record_size;

    output.type =
        type_ref_from_raw(
            read_u32(record));

    output.state =
        read_u32(
            record + 4);

    return static_cast<bool>(
        output.type);
}

bool compiled_project_view::object(
    object_handle handle,
    object_entry& output) const noexcept {

    return object_slot_live(
               handle) &&
        object_raw(
            handle,
            output);
}

identity_ref compiled_project_view::identity(
    object_handle handle) const noexcept {

    if (!handle ||
        handle.value() >
            object_count_value) {

        return {};
    }

    const auto& values =
        section(
            compiled_project_section::
                object_identities);

    const auto* record =
        values.data +
        static_cast<std::size_t>(
            handle.value() - 1) *
            object_identity_size;

    return identity_from_raw(
        read_u32(record));
}

object_handle compiled_project_view::object_location(
    identity_ref identity_value) const noexcept {

    if (!identity_valid(
            identity_value) ||
        identity_value.kind() !=
            identity_kind::object ||
        identity_value.slot() >
            identity_count_value) {

        return {};
    }

    const auto& values =
        section(
            compiled_project_section::
                graph_identity_index);

    const auto location =
        read_u32(
            values.data +
            static_cast<std::size_t>(
                identity_value.slot()) *
                graph_identity_record_size);

    if (graph_location_kind(
            location) != 2) {

        return {};
    }

    const auto handle =
        object_from_raw(
            graph_location_slot(
                location));

    return handle &&
        identity(handle) ==
            identity_value
        ? handle
        : object_handle{};
}

object_handle compiled_project_view::find_object(
    identity_ref identity_value) const noexcept {

    return object_location(
        identity_value);
}

object_handle compiled_project_view::find_object_lineage(
    identity_ref identity_value) const noexcept {

    if (!identity_valid(
            identity_value) ||
        identity_value.kind() !=
            identity_kind::object ||
        identity_value.slot() >
            identity_count_value) {

        return {};
    }

    const auto& values =
        section(
            compiled_project_section::
                graph_identity_index);

    const auto location =
        read_u32(
            values.data +
            static_cast<std::size_t>(
                identity_value.slot()) *
                graph_identity_record_size);

    const auto kind =
        graph_location_kind(
            location);

    if (kind != 2 &&
        kind !=
            graph_location_inactive_kind) {

        return {};
    }

    const auto handle =
        object_from_raw(
            graph_location_slot(
                location));

    return handle &&
        identity(handle) ==
            identity_value
        ? handle
        : object_handle{};
}

bool compiled_project_view::construction(
    object_handle object_value,
    construction_value& output) const noexcept {

    output = {};

    object_entry entry;

    if (!object(
            object_value,
            entry)) {

        return false;
    }

    if (!entry.non_default_initializer()) {
        return entry.construction_slot() == 0;
    }

    const auto slot =
        entry.construction_slot();

    const auto& values =
        section(
            compiled_project_section::
                object_construction);

    if (slot == 0 ||
        slot > values.count) {

        return false;
    }

    const auto* record =
        values.data +
        static_cast<std::size_t>(
            slot - 1) *
            construction_record_size;

    output.low =
        read_u32(record);

    output.high =
        read_u32(
            record + 4);

    output.operand =
        read_u32(
            record + 8);

    output.kind =
        static_cast<construction_kind>(
            read_u32(
                record + 12));

    return valid_construction(output);
}


bool compiled_project_view::indexed_array_member(
    type_ref input_type, type_ref& array_type,
    std::size_t& member_offset_index, std::int32_t& lower,
    indexed_record_path& path) const noexcept {

    type_handle handle;
    if (!named(input_type, handle) ||
        !find_indexed_record(handle,
            [&](type_handle item, type_entry& value) { return type(item, value); },
            [&](type_handle, std::size_t, std::size_t slot) {
                base_record base;
                return base_at(slot, base) ? find_type(base.type) : type_handle{};
            }, path))
        return false;

    type_entry record;
    if (!type(path.owner, record)) return false;
    const auto index = static_cast<std::uint32_t>(record.index_member_slot() - 1);
    member_record field;
    derived_type_record array;
    if (!member(path.owner, index, field) || !derived(field.type, array) ||
        array.kind != derived_type_kind::bounded_array)
        return false;

    array_type = field.type;
    member_offset_index = static_cast<std::size_t>(record.members.begin) + index;
    lower = array_origin(field.reserved);
    return true;
}

bool compiled_project_view::endpoint_path(
    endpoint_path_handle path,
    endpoint_path_record& output) const noexcept {

    output = {};

    if (!path) {
        return false;
    }

    const auto& values =
        section(
            compiled_project_section::
                endpoint_paths);

    if (path.value() >
        values.count) {

        return false;
    }

    const auto* record =
        values.data +
        static_cast<std::size_t>(
            path.value() - 1) *
            endpoint_path_record_size;

    output.steps = {
        read_u32(record),
        read_u32(record + 4),
    };

    output.root_type =
        type_ref_from_raw(
            read_u32(record + 8));

    output.value_type =
        type_ref_from_raw(
            read_u32(record + 12));

    const auto step_count =
        endpoint_path_step_count();

    return output.steps.begin <=
            step_count &&
        output.steps.count <=
            step_count -
                output.steps.begin &&
        output.root_type &&
        output.value_type;
}

bool compiled_project_view::endpoint_path_step_at(
    std::size_t index,
    endpoint_path_step& output) const noexcept {

    output = {};

    const auto& values =
        section(
            compiled_project_section::
                endpoint_path_steps);

    if (index >=
        values.count) {

        return false;
    }

    const auto* record =
        values.data +
        index *
            endpoint_path_step_record_size;

    output.value =
        read_u64(record);

    output.kind =
        static_cast<endpoint_path_step_kind>(
            static_cast<std::uint8_t>(
                record[8]));

    if (!valid_endpoint_path_step_kind(
            output.kind) ||
        !zero_bytes(
            record + 9,
            7)) {

        output = {};
        return false;
    }

    return true;
}

endpoint_path_handle
compiled_project_view::find_endpoint_path(
    type_ref root_type,
    std::span<const endpoint_path_step> steps) const noexcept {

    if (!type_ref_from_raw(
            root_type.value()) ||
        steps.size() >
            (std::numeric_limits<
                std::uint32_t>::max)()) {

        return {};
    }

    const auto& index =
        section(
            compiled_project_section::
                endpoint_path_index);

    if (index.count == 0 ||
        (index.count &
            (index.count - 1)) != 0) {

        return {};
    }

    const auto hash =
        endpoint_path_hash(
            root_type,
            [&steps](
                std::size_t position,
                endpoint_path_step& output) noexcept {

                if (position >=
                    steps.size()) {

                    return false;
                }

                output =
                    steps[position];

                return true;
            },
            0,
            static_cast<std::uint32_t>(
                steps.size()));

    if (hash == 0) {
        return {};
    }

    const auto fingerprint =
        identity_fingerprint(
            hash);

    const auto mask =
        index.count - 1;

    auto position =
        hash &
        mask;

    for (std::uint64_t probe = 0;
         probe < index.count;
         ++probe) {

        const auto* slot =
            index.data +
            static_cast<std::size_t>(
                position) *
                index_record_size;

        const auto raw =
            read_u32(
                slot + 4);

        if (raw == 0) {
            return {};
        }

        if (read_u32(slot) ==
                fingerprint &&
            raw <=
                endpoint_path_count()) {

            const endpoint_path_handle candidate{
                raw};

            endpoint_path_record record;

            if (endpoint_path(
                    candidate,
                    record) &&
                record.root_type ==
                    root_type &&
                record.steps.count ==
                    steps.size()) {

                bool equal = true;

                for (std::size_t local = 0;
                     local < steps.size();
                     ++local) {

                    endpoint_path_step existing;

                    if (!endpoint_path_step_at(
                            static_cast<std::size_t>(
                                record.steps.begin) +
                                local,
                            existing) ||
                        existing !=
                            steps[local]) {

                        equal = false;
                        break;
                    }
                }

                if (equal) {
                    return candidate;
                }
            }
        }

        position =
            (position + 1) &
            mask;
    }

    return {};
}


link_handle compiled_project_view::link_at(
    std::size_t index) const noexcept {

    if (index >=
        link_count_value) {

        return {};
    }

    const auto handle =
        link_from_raw(
            static_cast<std::uint32_t>(
                index + 1));

    return link_slot_live(
        handle)
        ? handle
        : link_handle{};
}

bool compiled_project_view::link_raw(
    link_handle handle,
    link_record& output) const noexcept {

    output = {};

    if (!handle ||
        handle.value() >
            link_count_value) {

        return false;
    }

    const auto& values =
        section(
            compiled_project_section::
                links);

    const auto* record =
        values.data +
        static_cast<std::size_t>(
            handle.value() - 1) *
            link_record_size;

    const auto source_object =
        identity_from_raw(
            read_u32(record));

    const auto source_endpoint =
        read_u32(
            record + 4);

    const auto target_object =
        identity_from_raw(
            read_u32(
                record + 8));

    const auto target_endpoint =
        read_u32(
            record + 12);

    if (!source_object ||
        source_object.kind() !=
            identity_kind::object ||
        !find_object_lineage(
            source_object) ||
        !target_object ||
        target_object.kind() !=
            identity_kind::object ||
        !find_object_lineage(
            target_object)) {

        return false;
    }

    // Direct member endpoints have both tag bits clear. They are the common
    // Runtime case, so validate both persisted words with one branch and avoid
    // path decoding/range checks entirely.
    if ((source_endpoint |
         target_endpoint) <=
        endpoint_path_handle::maximum_slot) {

        output.source = {
            source_object,
            endpoint_ref{
                source_endpoint},
        };

        output.target = {
            target_object,
            endpoint_ref{
                target_endpoint},
        };

        return true;
    }

    output.source = {
        source_object,
        endpoint_ref::from_raw(
            source_endpoint),
    };

    output.target = {
        target_object,
        endpoint_ref::from_raw(
            target_endpoint),
    };

    if (!output.source.member ||
        !output.target.member) {

        output = {};
        return false;
    }

    const auto path_count =
        endpoint_path_count();

    if ((output.source.member.is_path() &&
         output.source.member.path().value() >
             path_count) ||
        (output.target.member.is_path() &&
         output.target.member.path().value() >
             path_count)) {

        output = {};
        return false;
    }

    return true;
}

bool compiled_project_view::link_slot_live(
    link_handle handle) const noexcept {
    if (shared_link_index.data) return shared_link_index.live(handle.value());

    link_record value;

    if (!link_raw(
            handle,
            value)) {

        return false;
    }

    const auto& index =
        section(
            compiled_project_section::
                link_target_index);

    if (index.count == 0 ||
        (index.count &
            (index.count - 1)) != 0) {

        return false;
    }

    const auto hash =
        link_target_hash(
            value.target);

    const auto fingerprint =
        identity_fingerprint(
            hash);

    const auto mask =
        index.count - 1;

    auto position =
        hash &
        mask;

    for (std::uint64_t probe = 0;
         probe < index.count;
         ++probe) {

        const auto* slot =
            index.data +
            static_cast<std::size_t>(
                position) *
                index_record_size;

        const auto raw =
            read_u32(
                slot + 4);

        if (raw == 0) {
            return false;
        }

        if (read_u32(slot) ==
                fingerprint &&
            (raw &
                link_handle::maximum_slot) ==
                handle.value()) {

            return (raw &
                link_target_state_mask) == 0;
        }

        position =
            (position + 1) &
            mask;
    }

    return false;
}

bool compiled_project_view::link(
    link_handle handle,
    link_record& output) const noexcept {

    return link_slot_live(
               handle) &&
        link_raw(
            handle,
            output);
}


bool compiled_project_view::constructor_default_header_at(
    std::size_t index, constructor_default& output) const noexcept {
    output = {};
    const auto& values = section(compiled_project_section::constructor_defaults);
    if (!valid() || index >= values.count) { return false; }
    const auto* record = values.data + index * 24;
    output.owner = identity_from_raw(read_u32(record));
    output.path = string_id{read_u32(record + 4)};
    output.value = {read_u32(record + 8), read_u32(record + 12),
        read_u32(record + 16), static_cast<construction_kind>(read_u32(record + 20))};
    if (!(output.owner && find_type(output.owner) && output.path &&
        output.path.value() <= string_count() && valid_construction(output.value) &&
        output.value.kind <= construction_kind::real)) { return false; }
    return !string(output.path).empty();
}

bool compiled_project_view::constructor_default_at(
    std::size_t index, constructor_default& output) const noexcept {
    output = {};
    const auto& values = section(compiled_project_section::constructor_defaults);
    if (!valid() || index >= values.count) { return false; }
    const auto* record = values.data + index * 24;
    output.owner = identity_from_raw(read_u32(record));
    output.path = string_id{read_u32(record + 4)};
    output.value = {read_u32(record + 8), read_u32(record + 12),
        read_u32(record + 16), static_cast<construction_kind>(read_u32(record + 20))};
    if (!(output.owner && find_type(output.owner) && output.path &&
        output.path.value() <= string_count() && valid_construction(output.value) &&
        output.value.kind <= construction_kind::real)) { return false; }
    const auto spelling = string(output.path);
    if (spelling.empty()) { return false; }
    constructor_path_reader path{spelling};
    type_ref target;
    auto owner = find_type(output.owner);
    while (!path.remaining.empty()) {
        std::string_view field;
        std::uint64_t index;
        if (!path.next(field, index)) { return false; }
        if (field.empty()) {
            derived_type_record array;
            if (!derived(target, array) || array.kind != derived_type_kind::bounded_array ||
                index >= array.payload) { return false; }
            target = array.child;
        } else {
            const auto name = find_string(field);
            if (!name || (target && !named(target, owner))) { return false; }
            constructor_member_lookup resolved;
            if (!find_constructor_member(*this, owner, name, resolved)) { return false; }
            target = resolved.member.type;
        }
    }
    type_entry scalar;
    const bool enum_target = target.kind() == type_ref_kind::named &&
        type(type_location(target), scalar) && (scalar.kind == graph_type_kind::enumeration || scalar.kind == graph_type_kind::nominal_scalar);
    return (target.kind() == type_ref_kind::intrinsic || enum_target) &&
        construction_compatible(*this, target, output.value);
}

bool compiled_project_view::initialization_at(
    std::size_t index,
    object_initialization_record& output) const noexcept {

    output = {};

    const auto& values =
        section(
            compiled_project_section::
                object_initializations);

    if (!valid() ||
        index >= values.count) {

        return false;
    }

    const auto* record =
        values.data +
        index *
            object_initialization_record_size;

    const auto object =
        identity_from_raw(
            read_u32(record));

    const auto endpoint =
        endpoint_ref::from_raw(
            read_u32(
                record + 4));

    if (!object ||
        object.kind() !=
            identity_kind::object ||
        !find_object(
            object) ||
        !endpoint) {

        return false;
    }

    if (endpoint.is_path() &&
        endpoint.path().value() >
            endpoint_path_count()) {

        return false;
    }

    construction_value value;

    value.low =
        read_u32(
            record + 8);

    value.high =
        read_u32(
            record + 12);

    value.operand =
        read_u32(
            record + 16);

    value.kind =
        static_cast<construction_kind>(
            read_u32(
                record + 20));

    if (!valid_construction(value)) {
        return false;
    }

    output = {
        {
            object,
            endpoint,
        },
        value,
    };

    return true;
}

std::size_t compiled_project_view::initialization_position(
    object_endpoint target) const noexcept {

    if (!target.object ||
        target.object.kind() !=
            identity_kind::object ||
        !find_object(
            target.object) ||
        !target.member) {

        return 0;
    }

    const auto& index =
        section(
            compiled_project_section::
                object_initialization_target_index);

    if (index.count == 0 ||
        (index.count &
            (index.count - 1)) != 0) {

        return 0;
    }

    const auto hash =
        link_target_hash(
            target);

    const auto fingerprint =
        identity_fingerprint(
            hash);

    const auto mask =
        index.count - 1;

    auto position =
        hash &
        mask;

    for (std::uint64_t probe = 0;
         probe < index.count;
         ++probe) {

        const auto* slot =
            index.data +
            static_cast<std::size_t>(
                position) *
                index_record_size;

        const auto raw =
            read_u32(
                slot + 4);

        if (raw == 0) {
            return 0;
        }

        if (read_u32(slot) ==
            fingerprint) {

            object_initialization_record
                candidate;

            if (raw <=
                    initialization_count() &&
                initialization_at(
                    raw - 1,
                    candidate) &&
                candidate.target ==
                    target) {

                return raw;
            }
        }

        position =
            (position + 1) &
            mask;
    }

    return 0;
}

bool compiled_project_view::initialization(
    object_endpoint target,
    object_initialization_record& output) const noexcept {

    output = {};

    const auto position =
        initialization_position(
            target);

    return position != 0 &&
        initialization_at(
            position - 1,
            output) &&
        output.target ==
            target;
}


link_handle compiled_project_view::find_link_target(
    object_endpoint target) const noexcept {
    if (shared_link_index.data) {
        const auto object = find_object(target.object);
        if (!object || !target.member) return {};
        const auto raw = shared_link_index.lookup(object.value() - 1, target.member.value());
        const auto handle = link_from_raw(raw);
        link_record record;
        return handle && shared_link_index.live(raw) && link_raw(handle, record) && record.target == target
            ? handle : link_handle{};
    }

    if (!target.object ||
        target.object.kind() !=
            identity_kind::object ||
        !find_object(
            target.object) ||
        !target.member) {

        return {};
    }

    const auto& index =
        section(
            compiled_project_section::
                link_target_index);

    if (index.count == 0 ||
        (index.count &
            (index.count - 1)) != 0) {

        return {};
    }

    const auto hash =
        link_target_hash(target);

    const auto fingerprint =
        identity_fingerprint(hash);

    const auto mask =
        index.count - 1;

    auto position =
        hash &
        mask;

    for (std::uint64_t probe = 0;
         probe < index.count;
         ++probe) {

        const auto* slot =
            index.data +
            static_cast<std::size_t>(
                position) *
                index_record_size;

        const auto raw =
            read_u32(
                slot + 4);

        if (raw == 0) {
            return {};
        }

        if (read_u32(slot) ==
            fingerprint) {

            if ((raw &
                    link_target_state_mask) != 0) {

                return {};
            }

            const auto candidate =
                link_from_raw(
                    raw &
                    link_handle::maximum_slot);

            link_record record;

            if (candidate &&
                link_raw(
                    candidate,
                    record) &&
                record.target == target) {

                return candidate;
            }
        }

        position =
            (position + 1) &
            mask;
    }

    return {};
}

link_handle compiled_project_view::find_link_target_lineage(
    object_endpoint target) const noexcept {
    if (shared_link_index.data) {
        const auto object = find_object_lineage(target.object);
        if (!object || !target.member) return {};
        const auto raw = shared_link_index.lookup(object.value() - 1, target.member.value());
        const auto handle = link_from_raw(raw);
        link_record record;
        return handle && link_raw(handle, record) && record.target == target
            ? handle : link_handle{};
    }

    if (!target.object ||
        target.object.kind() !=
            identity_kind::object ||
        !find_object_lineage(
            target.object) ||
        !target.member) {

        return {};
    }

    const auto& index =
        section(
            compiled_project_section::
                link_target_index);

    if (index.count == 0 ||
        (index.count &
            (index.count - 1)) != 0) {

        return {};
    }

    const auto hash =
        link_target_hash(target);

    const auto fingerprint =
        identity_fingerprint(hash);

    const auto mask =
        index.count - 1;

    auto position =
        hash &
        mask;

    for (std::uint64_t probe = 0;
         probe < index.count;
         ++probe) {

        const auto* slot =
            index.data +
            static_cast<std::size_t>(
                position) *
                index_record_size;

        const auto raw =
            read_u32(
                slot + 4);

        if (raw == 0) {
            return {};
        }

        if (read_u32(slot) ==
            fingerprint) {

            const auto state =
                raw &
                link_target_state_mask;

            if (state != 0 &&
                state !=
                    link_target_inactive_flag) {

                return {};
            }

            const auto candidate =
                link_from_raw(
                    raw &
                    link_handle::maximum_slot);

            link_record record;

            if (candidate &&
                link_raw(
                    candidate,
                    record) &&
                record.target == target) {

                return candidate;
            }
        }

        position =
            (position + 1) &
            mask;
    }

    return {};
}

link_handle compiled_project_view::find_link_target(
    object_handle object,
    std::uint32_t local_member) const noexcept {

    if (!object) {
        return {};
    }

    const auto object_identity =
        identity(
            object);

    return object_identity
        ? find_link_target({
            object_identity,
            endpoint_ref{
                member_from_raw(
                    local_member)},
        })
        : link_handle{};
}

bool compiled_project_view::assign(
    std::size_t index,
    std::string_view& source,
    std::string_view& target) const noexcept {

    source = {};
    target = {};

    if (index >=
        assign_count_value) {

        return false;
    }

    const auto& records =
        section(
            compiled_project_section::
                assign_records);

    const auto& data =
        section(
            compiled_project_section::
                assign_bytes);

    const auto* record =
        records.data +
        index *
            assign_record_size;

    const auto source_offset =
        read_u32(record);

    const auto source_length =
        read_u32(
            record + 4);

    const auto target_offset =
        read_u32(
            record + 8);

    const auto target_length =
        read_u32(
            record + 12);

    if (source_length == 0 ||
        target_length == 0 ||
        source_offset >
            data.count ||
        source_length >
            data.count -
                source_offset ||
        target_offset >
            data.count ||
        target_length >
            data.count -
                target_offset) {

        return false;
    }

    source = {
        reinterpret_cast<const char*>(
            data.data +
            source_offset),
        source_length,
    };

    target = {
        reinterpret_cast<const char*>(
            data.data +
            target_offset),
        target_length,
    };

    return true;
}

bool compiled_project_view::assign_file(
    std::size_t index,
    file_id& output) const noexcept {

    output = {};

    const auto& values =
        section(
            compiled_project_section::
                assign_files);

    if (!valid() ||
        index >= assign_count_value ||
        index >= values.count) {

        return false;
    }

    const file_id value{
        read_u32(
            values.data +
                index * 4)};

    if (!value ||
        value.value() >
            source_file_count()) {

        return false;
    }

    output = value;
    return true;
}


compiled_project_image_result
compiled_project_view::verify_contents(std::source_location caller) const noexcept {
    cw_bind_lifetime_profile::Scope profile_scope("verify_contents", bytes, caller);

    if (!valid()) {
        return compiled_project_image_result::
            invalid_state;
    }

    constructor_default previous_default{};
    for (std::size_t i = 0; i < constructor_default_count(); ++i) {
        constructor_default current{};
        if (!constructor_default_at(i, current) ||
            (i != 0 && (current.owner.value() < previous_default.owner.value() ||
                (current.owner == previous_default.owner &&
                 current.path.value() <= previous_default.path.value())))) {
            return compiled_project_image_result::invalid_image;
        }
        previous_default = current;
    }

    const auto source_result = verify_sources();
    if (source_result != compiled_project_image_result::success)
        return source_result;

    // Payload correctness is established by the semantic/structural audit
    // below. Normal BUILD mutates only changed records and the append tail, so
    // compiled.bin does not require an O(total payload) checksum pass.

    const auto reference_binding_compatible =
        [this](
            type_ref target,
            type_ref source) noexcept {

            if (pointer_address_compatible(*this, target, source)) return true;

            derived_type_record target_type;

            if (!derived(
                    target,
                    target_type) ||
                (target_type.kind !=
                     derived_type_kind::lvalue_reference &&
                 target_type.kind !=
                     derived_type_kind::rvalue_reference)) {

                return false;
            }

            derived_type_record source_type;

            if (derived(
                    source,
                    source_type) &&
                (source_type.kind ==
                     derived_type_kind::lvalue_reference ||
                 source_type.kind ==
                     derived_type_kind::rvalue_reference)) {

                source = source_type.child;
            }

            return qualified_object_compatible(*this, target_type.child, source);
        };

    // Strings are dense in V4. Numeric string_id slots are therefore preserved
    // exactly without a remap table.
    const auto& string_core =
        section(
            compiled_project_section::
                string_core);

    const auto& string_bytes =
        section(
            compiled_project_section::
                string_bytes);

    std::uint64_t expected_string_offset = 0;

    for (std::size_t index = 0;
         index <
            string_count_value;
         ++index) {

        const auto* record =
            string_core.data +
            index *
                string_core_size;

        const auto offset =
            read_u32(record);

        const auto length =
            read_u32(
                record + 4);

        if (length == 0 ||
            offset !=
                expected_string_offset ||
            length >
                string_bytes.count -
                    expected_string_offset) {

            return compiled_project_image_result::
                invalid_image;
        }

        const string_id id{
            static_cast<std::uint32_t>(
                index + 1)};

        const auto value =
            string(id);

        if (value.empty() ||
            find_string(value) !=
                id) {

            return compiled_project_image_result::
                invalid_image;
        }

        expected_string_offset +=
            length;
    }

    if (expected_string_offset !=
        string_bytes.count) {

        return compiled_project_image_result::
            invalid_image;
    }

    const auto& string_index =
        section(
            compiled_project_section::
                string_index);

    std::size_t indexed_strings = 0;

    for (std::uint64_t index = 0;
         index <
            string_index.count;
         ++index) {

        const auto* slot =
            string_index.data +
            static_cast<std::size_t>(
                index) *
                index_record_size;

        const auto fingerprint =
            read_u32(slot);

        const auto raw =
            read_u32(
                slot + 4);

        if (raw == 0) {
            if (fingerprint != 0) {
                return compiled_project_image_result::
                    invalid_image;
            }

            continue;
        }

        const auto id =
            string_from_raw(raw);

        const auto value =
            string(id);

        if (!id ||
            value.empty() ||
            fingerprint !=
                string_hash(value) ||
            find_string(value) !=
                id) {

            return compiled_project_image_result::
                invalid_image;
        }

        ++indexed_strings;
    }

    if (indexed_strings !=
        string_count_value) {

        return compiled_project_image_result::
            invalid_image;
    }

    const auto root =
        identity_root();

    if (!root ||
        root.slot() != 1 ||
        root.kind() !=
            identity_kind::root ||
        identity_parent(root) ||
        identity_name(root)) {

        return compiled_project_image_result::
            invalid_image;
    }

    const auto& identity_core =
        section(
            compiled_project_section::
                identity_core);

    for (std::uint32_t slot = 2;
         slot <= identity_count_value;
         ++slot) {

        const auto* record =
            identity_core.data +
            static_cast<std::size_t>(
                slot - 1) *
                identity_core_size;

        const auto raw =
            read_u32(record);

        const auto parent_raw =
            read_u32(
                record + 4);

        const auto name_raw =
            read_u32(
                record + 8);

        const auto identity =
            identity_from_raw(raw);

        const auto parent =
            identity_from_raw(
                parent_raw);

        const auto name =
            string_from_raw(
                name_raw);

        if (!identity ||
            identity.slot() != slot ||
            identity.kind() ==
                identity_kind::root ||
            !parent ||
            parent.slot() >= slot ||
            !name ||
            find_identity(
                parent,
                name,
                identity.kind()) !=
                    identity) {

            return compiled_project_image_result::
                invalid_image;
        }
    }

    const auto& identity_index =
        section(
            compiled_project_section::
                identity_index);

    std::size_t indexed_identities = 0;

    for (std::uint64_t index = 0;
         index <
            identity_index.count;
         ++index) {

        const auto* slot =
            identity_index.data +
            static_cast<std::size_t>(
                index) *
                index_record_size;

        const auto fingerprint =
            read_u32(slot);

        const auto raw =
            read_u32(
                slot + 4);

        if (raw == 0) {
            if (fingerprint != 0) {
                return compiled_project_image_result::
                    invalid_image;
            }

            continue;
        }

        const auto identity =
            identity_from_raw(raw);

        if (!identity ||
            identity.kind() ==
                identity_kind::root) {

            return compiled_project_image_result::
                invalid_image;
        }

        const auto parent =
            identity_parent(identity);

        const auto name =
            identity_name(identity);

        const auto hash =
            identity_hash(
                parent.value(),
                name.value(),
                static_cast<std::uint32_t>(
                    identity.kind()));

        if (!parent ||
            !name ||
            fingerprint !=
                identity_fingerprint(hash) ||
            find_identity(
                parent,
                name,
                identity.kind()) !=
                    identity) {

            return compiled_project_image_result::
                invalid_image;
        }

        ++indexed_identities;
    }

    if (indexed_identities + 1 !=
        identity_count_value) {

        return compiled_project_image_result::
            invalid_image;
    }

    const auto& members =
        section(
            compiled_project_section::
                members);

    const auto& construction_values =
        section(
            compiled_project_section::
                member_construction);

    const auto& bases =
        section(
            compiled_project_section::
                bases);

    // Cold audit marks ownership once so overlap/orphan validation stays O(n).
    std::vector<std::uint8_t> member_owners;
    std::vector<std::uint8_t> base_owners;
    std::vector<std::uint32_t> direct_base_seen;
    std::vector<std::uint8_t> inheritance_state;

    try {
        member_owners.assign(
            static_cast<std::size_t>(
                members.count),
            0);

        base_owners.assign(
            static_cast<std::size_t>(
                bases.count),
            0);

        direct_base_seen.assign(
            type_count_value,
            0);

        inheritance_state.assign(
            type_count_value,
            0);
    }
    catch (...) {
        return compiled_project_image_result::
            failed;
    }

    for (std::size_t index = 0;
         index <
            type_count_value;
         ++index) {

        const auto handle =
            type_at(index);

        type_entry type_value;

        const auto identity_value =
            identity(handle);

        if (!type(
                handle,
                type_value) ||
            !type_value.valid_kind() ||
            !valid_record_kind(
                type_value.record_kind) ||
            (type_value.flags &
                ~graph_type_flag_mask) != 0 ||
            !identity_value ||
            identity_value.kind() !=
                identity_kind::type ||
            find_type(identity_value) !=
                handle) {

            return compiled_project_image_result::
                invalid_image;
        }

        if (!type_value.defined()) {
            if (type_value.members.begin != 0 ||
                type_value.members.count != 0 ||
                type_value.bases.begin != 0 ||
                type_value.bases.count != 0 ||
                type_value.polymorphic()) {

                return compiled_project_image_result::
                    invalid_image;
            }

            continue;
        }

        if (type_value.record_kind ==
                graph_record_kind::union_type &&
            (type_value.bases.count != 0 ||
             type_value.polymorphic())) {

            return compiled_project_image_result::
                invalid_image;
        }

        const auto base_begin =
            static_cast<std::uint64_t>(
                type_value.bases.begin);

        const auto base_count =
            static_cast<std::uint64_t>(
                type_value.bases.count);

        if (base_begin >
                bases.count ||
            base_count >
                bases.count -
                    base_begin) {

            return compiled_project_image_result::
                invalid_image;
        }

        const auto direct_base_marker =
            static_cast<std::uint32_t>(
                index + 1);

        bool inherited_polymorphic = false;

        for (std::uint32_t local = 0;
             local <
                type_value.bases.count;
             ++local) {

            const auto global =
                base_begin +
                local;

            auto& owner =
                base_owners[
                    static_cast<std::size_t>(
                        global)];

            if (owner != 0) {
                return compiled_project_image_result::
                    invalid_image;
            }

            owner = 1;

            base_record base;

            if (!base_at(
                    static_cast<std::size_t>(
                        global),
                    base) ||
                base.type ==
                    identity_value) {

                return compiled_project_image_result::
                    invalid_image;
            }

            const auto base_handle =
                find_type(
                    base.type);

            type_entry base_type;

            if (!base_handle ||
                !type(
                    base_handle,
                    base_type) ||
                !base_type.defined() ||
                base_type.kind !=
                    graph_type_kind::record ||
                base_type.record_kind ==
                    graph_record_kind::union_type) {

                return compiled_project_image_result::
                    invalid_image;
            }

            const auto base_slot =
                static_cast<std::size_t>(
                    base_handle.value() - 1);

            if (direct_base_seen[
                    base_slot] ==
                direct_base_marker) {

                return compiled_project_image_result::
                    invalid_image;
            }

            direct_base_seen[
                base_slot] =
                    direct_base_marker;

            inherited_polymorphic =
                inherited_polymorphic ||
                base_type.polymorphic();
        }

        if (inherited_polymorphic &&
            !type_value.polymorphic()) {

            return compiled_project_image_result::
                invalid_image;
        }

        const auto begin =
            static_cast<std::uint64_t>(
                type_value.members.begin);

        const auto count =
            static_cast<std::uint64_t>(
                type_value.members.count);

        if (begin >
                members.count ||
            count >
                members.count -
                    begin) {

            return compiled_project_image_result::
                invalid_image;
        }

        for (std::uint32_t local = 0;
             local <
                type_value.members.count;
             ++local) {

            const auto global =
                begin +
                local;

            auto& owner =
                member_owners[
                    static_cast<std::size_t>(
                        global)];

            if (owner != 0) {
                return compiled_project_image_result::
                    invalid_image;
            }

            owner = 1;

            const auto member_value =
                member_from_raw(local);

            const bool index_member = type_value.index_member_slot() == local + 1;
            derived_type_record indexed_array;
            member_record member_record_value;
            construction_value construction_value_value;

            if (!member(
                    handle,
                    member_value,
                    member_record_value) ||
                find_member(
                    handle,
                    member_record_value.name) !=
                    member_value ||
                !construction(
                    handle,
                    member_value,
                    construction_value_value) ||
                !valid_member_access(
                    member_record_value.access) ||
                !member_record_value.name ||
                !member_record_value.type ||
                (index_member
                    ? (!derived(member_record_value.type, indexed_array) ||
                       indexed_array.kind != derived_type_kind::bounded_array)
                    : array_origin(member_record_value.reserved) != 0) ||
                !construction_compatible(
                    *this,
                    member_record_value.type,
                    construction_value_value) ||
                (construction_value_value.kind ==
                        construction_kind::
                            member_binding &&
                 construction_value_value.operand >
                    type_value.members.count)) {

                return compiled_project_image_result::
                    invalid_image;
            }

            if (type_value.kind == graph_type_kind::enumeration &&
                (member_record_value.type.kind() != type_ref_kind::intrinsic ||
                 member_record_value.type.payload() != static_cast<std::uint32_t>(type_value.enum_underlying()) ||
                 (construction_value_value.kind != construction_kind::signed_integer &&
                  construction_value_value.kind != construction_kind::unsigned_integer) ||
                 !enum_value_fits(type_value.enum_underlying(), construction_value_value)))
                return compiled_project_image_result::invalid_image;

            if (construction_value_value.kind ==
                construction_kind::member_binding) {

                member_record bound;

                if (!member(
                        handle,
                        member_from_raw(
                            construction_value_value.operand - 1),
                        bound) ||
                    !reference_binding_compatible(member_record_value.type, bound.type)) {

                    return compiled_project_image_result::
                        invalid_image;
                }
            }

            if (construction_value_value.kind ==
                construction_kind::object_binding) {

                const auto bound_identity =
                    identity_from_raw(
                        construction_value_value.operand);

                const auto bound_handle =
                    find_object(
                        bound_identity);

                object_entry bound;

                if (!bound_identity ||
                    bound_identity.kind() !=
                        identity_kind::object ||
                    !bound_handle ||
                    !object(
                        bound_handle,
                        bound) ||
                    !bound.internal_static() ||
                    (!reference_binding_compatible(member_record_value.type, bound.type) &&
                     !literal_pointer_binding_compatible(*this, member_record_value.type, bound.type))) {

                    return compiled_project_image_result::
                        invalid_image;
                }
            }
        }
    }

    struct inheritance_frame final {
        type_handle type{};
        std::uint32_t next = 0;
    };

    std::vector<inheritance_frame>
        inheritance_stack;

    try {
        inheritance_stack.reserve(
            type_count_value);
    }
    catch (...) {
        return compiled_project_image_result::
            failed;
    }

    for (std::size_t index = 0;
         index <
            type_count_value;
         ++index) {

        if (inheritance_state[index] != 0) {
            continue;
        }

        const auto inheritance_root =
            type_at(index);

        type_entry root_type;

        if (!type(
                inheritance_root,
                root_type)) {

            return compiled_project_image_result::
                invalid_image;
        }

        if (!root_type.defined()) {
            inheritance_state[index] = 2;
            continue;
        }

        inheritance_state[index] = 1;

        inheritance_stack.push_back({
            inheritance_root,
            0,
        });

        while (!inheritance_stack.empty()) {
            auto& frame =
                inheritance_stack.back();

            type_entry current;

            if (!type(
                    frame.type,
                    current) ||
                !current.defined()) {

                return compiled_project_image_result::
                    invalid_image;
            }

            if (frame.next >=
                current.bases.count) {

                inheritance_state[
                    frame.type.value() - 1] =
                        2;

                inheritance_stack.pop_back();
                continue;
            }

            base_record base;

            if (!base_at(
                    static_cast<std::size_t>(
                        current.bases.begin) +
                        frame.next,
                    base)) {

                return compiled_project_image_result::
                    invalid_image;
            }

            ++frame.next;

            const auto base_handle =
                find_type(
                    base.type);

            if (!base_handle) {
                return compiled_project_image_result::
                    invalid_image;
            }

            const auto base_slot =
                static_cast<std::size_t>(
                    base_handle.value() - 1);

            if (inheritance_state[
                    base_slot] == 1) {

                return compiled_project_image_result::
                    invalid_image;
            }

            if (inheritance_state[
                    base_slot] == 2) {

                continue;
            }

            inheritance_state[
                base_slot] = 1;

            inheritance_stack.push_back({
                base_handle,
                0,
            });
        }
    }

    for (const auto owner :
         member_owners) {

        if (owner == 0) {
            return compiled_project_image_result::
                invalid_image;
        }
    }

    for (const auto owner :
         base_owners) {

        if (owner == 0) {
            return compiled_project_image_result::
                invalid_image;
        }
    }

    const auto& member_lookup =
        section(
            compiled_project_section::
                member_name_index);

    std::uint64_t indexed_members = 0;

    for (std::uint64_t index = 0;
         index <
            member_lookup.count;
         ++index) {

        const auto* slot =
            member_lookup.data +
            static_cast<std::size_t>(
                index) *
                index_record_size;

        const auto fingerprint =
            read_u32(slot);

        const auto raw =
            read_u32(
                slot + 4);

        if (raw == 0) {
            if (fingerprint != 0) {
                return compiled_project_image_result::
                    invalid_image;
            }

            continue;
        }

        if (fingerprint == 0 ||
            raw >
                members.count) {

            return compiled_project_image_result::
                invalid_image;
        }

        ++indexed_members;
    }

    if (indexed_members !=
        members.count) {

        return compiled_project_image_result::
            invalid_image;
    }

    if (members.count !=
        construction_values.count) {

        return compiled_project_image_result::
            invalid_image;
    }

        const auto& derived_values =
        section(
            compiled_project_section::
                derived_types);

    for (std::uint32_t slot = 1;
         slot <= derived_values.count;
         ++slot) {

        const type_ref type{
            (static_cast<std::uint32_t>(
                 type_ref_kind::derived) << 30) |
            slot};

        derived_type_record value;

        if (!derived(
                type,
                value) ||
            !valid_derived_kind(
                value.kind)) {

            return compiled_project_image_result::
                invalid_image;
        }

        if (value.child.kind() ==
                type_ref_kind::derived &&
            value.child.payload() >= slot) {

            return compiled_project_image_result::
                invalid_image;
        }

        if (find_derived(
                value.child,
                value.kind,
                value.payload) !=
            type) {

            return compiled_project_image_result::
                invalid_image;
        }
    }

    for (std::size_t index = 0;
         index <
            object_count_value;
         ++index) {

        const auto handle =
            object_at(index);

        object_entry value;
        construction_value initial;

        const auto identity_value =
            identity(handle);

        if (!object(
                handle,
                value) ||
            !construction(
                handle,
                initial) ||
            !value.type ||
            !identity_value ||
            identity_value.kind() !=
                identity_kind::object ||
            find_object(identity_value) !=
                handle) {

            return compiled_project_image_result::
                invalid_image;
        }

        if (value.non_default_initializer()) {
            if (value.construction_slot() !=
                    handle.value() ||
                !construction_compatible(
                    *this,
                    value.type,
                    initial) ||
                initial.kind ==
                    construction_kind::member_binding ||
                initial.kind ==
                    construction_kind::object_binding) {

                return compiled_project_image_result::
                    invalid_image;
            }
        }
        else if (value.construction_slot() != 0 ||
                 initial != construction_value{}) {

            return compiled_project_image_result::
                invalid_image;
        }
    }

    const auto& graph_identity =
        section(
            compiled_project_section::
                graph_identity_index);

    for (std::size_t slot = 0;
         slot <=
            identity_count_value;
         ++slot) {

        const auto location =
            read_u32(
                graph_identity.data +
                slot *
                    graph_identity_record_size);

        if (slot == 0) {
            if (location != 0) {
                return compiled_project_image_result::
                    invalid_image;
            }

            continue;
        }

        const auto* identity_record =
            identity_core.data +
            (slot - 1) *
                identity_core_size;

        const auto identity_value =
            identity_from_raw(
                read_u32(
                    identity_record));

        if (!identity_value ||
            identity_value.slot() !=
                slot) {

            return compiled_project_image_result::
                invalid_image;
        }

        switch (identity_value.kind()) {
        case identity_kind::root:
        case identity_kind::namespace_scope:
            if (location != 0) {
                return compiled_project_image_result::
                    invalid_image;
            }
            break;

        case identity_kind::type: {
            if (location == 0) {
                break;
            }

            if (graph_location_kind(
                    location) != 1) {

                return compiled_project_image_result::
                    invalid_image;
            }

            const auto handle =
                type_from_raw(
                    graph_location_slot(
                        location));

            if (!handle ||
                identity(handle) !=
                    identity_value) {

                return compiled_project_image_result::
                    invalid_image;
            }
            break;
        }

        case identity_kind::object: {
            if (location == 0) {
                break;
            }

            if (graph_location_kind(
                    location) != 2) {

                return compiled_project_image_result::
                    invalid_image;
            }

            const auto handle =
                object_from_raw(
                    graph_location_slot(
                        location));

            if (!handle ||
                identity(handle) !=
                    identity_value) {

                return compiled_project_image_result::
                    invalid_image;
            }
            break;
        }
        }
    }


    // Endpoint paths are canonical semantic subobject paths. Cold audit
    // validates both path semantics and the persisted canonical index.
    {
        const auto& path_index =
            section(
                compiled_project_section::
                    endpoint_path_index);

        std::size_t indexed_paths = 0;
        std::uint32_t expected_step_begin = 0;

        for (std::size_t index = 0;
             index <
                endpoint_path_count();
             ++index) {

            const auto handle =
                endpoint_path_handle{
                    static_cast<std::uint32_t>(
                        index + 1)};

            endpoint_path_record path;

            if (!endpoint_path(
                    handle,
                    path) ||
                path.steps.begin !=
                    expected_step_begin) {

                return compiled_project_image_result::
                    invalid_image;
            }

            auto current_type =
                path.root_type;

            for (std::uint32_t local = 0;
                 local <
                    path.steps.count;
                 ++local) {

                endpoint_path_step step;

                if (!endpoint_path_step_at(
                        static_cast<std::size_t>(
                            path.steps.begin) +
                            local,
                        step)) {

                    return compiled_project_image_result::
                        invalid_image;
                }

                derived_type_record derived_value;

                while (derived(
                           current_type,
                           derived_value) &&
                       (derived_value.kind ==
                            derived_type_kind::const_qualified ||
                        derived_value.kind ==
                            derived_type_kind::volatile_qualified)) {

                    current_type =
                        derived_value.child;
                }

                if (step.kind == endpoint_path_step_kind::dereference) {
                    if (step.value != 0 || !derived(current_type, derived_value) ||
                        (derived_value.kind != derived_type_kind::lvalue_reference && derived_value.kind != derived_type_kind::rvalue_reference && derived_value.kind != derived_type_kind::pointer)) {
                        return compiled_project_image_result::invalid_image;
                    }
                    current_type = derived_value.child;
                    continue;
                }
                if (step.kind == endpoint_path_step_kind::base) {
                    type_handle record_handle;
                    type_entry record;
                    base_record base;
                    if (!named(current_type, record_handle) || !type(record_handle, record) ||
                        step.value >= record.bases.count ||
                        !base_at(record.bases.begin + static_cast<std::size_t>(step.value), base) || base.virtual_base()) {
                        return compiled_project_image_result::invalid_image;
                    }
                    current_type = named(find_type(base.type));
                    continue;
                }
                if (step.kind ==
                    endpoint_path_step_kind::array_index) {

                    if (!derived(
                            current_type,
                            derived_value) ||
                        derived_value.kind !=
                            derived_type_kind::bounded_array ||
                        step.value >=
                            derived_value.payload) {

                        return compiled_project_image_result::
                            invalid_image;
                    }

                    current_type =
                        derived_value.child;
                    continue;
                }

                if (step.value >
                    (std::numeric_limits<std::uint32_t>::max)()) {

                    return compiled_project_image_result::
                        invalid_image;
                }

                if (current_type.kind() !=
                    type_ref_kind::named) {

                    return compiled_project_image_result::
                        invalid_image;
                }

                type_handle record_handle;

                type_entry record;
                member_record member_value;

                if (!named(
                        current_type,
                        record_handle) ||
                    !type(
                        record_handle,
                        record) ||
                    record.kind != graph_type_kind::record ||
                    step.value >= record.members.count ||
                    !member(
                        record_handle,
                        static_cast<std::uint32_t>(
                            step.value),
                        member_value)) {

                    return compiled_project_image_result::
                        invalid_image;
                }

                current_type =
                    member_value.type;
            }

            if (current_type !=
                path.value_type) {

                return compiled_project_image_result::
                    invalid_image;
            }

            const auto hash =
                endpoint_path_hash(
                    path.root_type,
                    [this](
                        std::size_t step,
                        endpoint_path_step& value) noexcept {
                        return endpoint_path_step_at(
                            step,
                            value);
                    },
                    path.steps.begin,
                    path.steps.count);

            if (hash == 0) {
                return compiled_project_image_result::
                    invalid_image;
            }

            const auto fingerprint =
                identity_fingerprint(
                    hash);

            auto position =
                hash &
                (path_index.count - 1);

            bool found = false;

            for (std::uint64_t probe = 0;
                 probe <
                    path_index.count;
                 ++probe) {

                const auto* slot =
                    path_index.data +
                    static_cast<std::size_t>(
                        position) *
                        index_record_size;

                const auto raw =
                    read_u32(
                        slot + 4);

                if (raw == 0) {
                    break;
                }

                if (read_u32(slot) ==
                        fingerprint &&
                    raw ==
                        handle.value()) {

                    found = true;
                    break;
                }

                position =
                    (position + 1) &
                    (path_index.count - 1);
            }

            if (!found) {
                return compiled_project_image_result::
                    invalid_image;
            }

            expected_step_begin +=
                path.steps.count;
        }

        if (expected_step_begin !=
            endpoint_path_step_count()) {

            return compiled_project_image_result::
                invalid_image;
        }

        for (std::uint64_t index = 0;
             index <
                path_index.count;
             ++index) {

            const auto* slot =
                path_index.data +
                static_cast<std::size_t>(
                    index) *
                    index_record_size;

            const auto fingerprint =
                read_u32(slot);

            const auto raw =
                read_u32(
                    slot + 4);

            if (raw == 0) {
                if (fingerprint != 0) {
                    return compiled_project_image_result::
                        invalid_image;
                }

                continue;
            }

            if (fingerprint == 0 ||
                raw >
                    endpoint_path_count()) {

                return compiled_project_image_result::
                    invalid_image;
            }

            ++indexed_paths;
        }

        if (indexed_paths !=
            endpoint_path_count()) {

            return compiled_project_image_result::
                invalid_image;
        }
    }

    // Object initialization is canonical final object state. The persisted
    // target index proves one final init per object subobject without an O(n)
    // temporary set during cold verification.
    {
        const auto endpoint_type =
            [this](
                object_endpoint endpoint,
                type_ref& output) noexcept {

                output = {};

                const auto object_handle_value =
                    find_object(
                        endpoint.object);

                object_entry object_value;

                if (!endpoint.object ||
                    endpoint.object.kind() !=
                        identity_kind::object ||
                    !object_handle_value ||
                    !object(
                        object_handle_value,
                        object_value) ||
                    !endpoint.member) {

                    return false;
                }

                if (endpoint.member.is_path()) {
                    endpoint_path_record path;

                    if (!endpoint_path(
                            endpoint.member.path(),
                            path) ||
                        path.root_type !=
                            object_value.type) {

                        return false;
                    }

                    output =
                        path.value_type;

                    return static_cast<bool>(
                        output);
                }

                auto object_type =
                    object_value.type;

                derived_type_record derived_value;

                while (derived(
                           object_type,
                           derived_value) &&
                       (derived_value.kind ==
                            derived_type_kind::const_qualified ||
                        derived_value.kind ==
                            derived_type_kind::volatile_qualified)) {

                    object_type =
                        derived_value.child;
                }

                if (object_type.kind() !=
                    type_ref_kind::named) {

                    return false;
                }

                type_handle record;
                type_entry record_entry;
                member_record member_value;

                if (!named(
                        object_type,
                        record) || !type(record, record_entry) ||
                    record_entry.kind != graph_type_kind::record ||
                    !member(
                        record,
                        endpoint.member.direct_member(),
                        member_value)) {

                    return false;
                }

                output =
                    member_value.type;

                return static_cast<bool>(
                    output);
            };

        const auto writable_scalar =
            [this](
                type_ref type) noexcept {

                derived_type_record derived_value;

                for (;;) {
                    if (!derived(
                            type,
                            derived_value)) {

                        break;
                    }

                    if (derived_value.kind ==
                        derived_type_kind::const_qualified) {

                        return false;
                    }

                    if (derived_value.kind ==
                        derived_type_kind::volatile_qualified) {

                        type =
                            derived_value.child;
                        continue;
                    }

                    break;
                }

                if (type.kind() ==
                    type_ref_kind::intrinsic) {

                    const auto intrinsic =
                        static_cast<intrinsic_type>(
                            type.payload());

                    return intrinsic >
                            intrinsic_type::none &&
                        intrinsic <=
                            intrinsic_type::nullptr_type &&
                        intrinsic !=
                            intrinsic_type::void_type;
                }

                if (type.kind() == type_ref_kind::named) {
                    type_entry entry;
                    return this->type(find_type(identity_ref::make(type.payload(), identity_kind::type)), entry) &&
                        (entry.kind == graph_type_kind::enumeration || entry.kind == graph_type_kind::nominal_scalar);
                }
                if (derived(type, derived_value) && derived_value.kind == derived_type_kind::bounded_array)
                    return derived_value.payload != 0 && derived_value.child.kind() == type_ref_kind::intrinsic &&
                        derived_value.child.payload() == static_cast<std::uint32_t>(intrinsic_type::char_type);
                return type.kind() ==
                        type_ref_kind::derived &&
                    derived(
                        type,
                        derived_value) &&
                    derived_value.kind ==
                        derived_type_kind::pointer;
            };

        for (std::size_t index = 0;
             index <
                 initialization_count();
             ++index) {

            object_initialization_record value;
            type_ref target_type;

            if (!initialization_at(
                    index,
                    value) ||
                !endpoint_type(
                    value.target,
                    target_type) ||
                !writable_scalar(
                    target_type) ||
                !construction_compatible(
                    *this,
                    target_type,
                    value.value) ||
                !valid_byte_patch_target(*this, value.target, value.value) ||
                !valid_byte_array_value(*this, value.value) ||
                initialization_position(
                    value.target) !=
                    index + 1) {

                return compiled_project_image_result::
                    invalid_image;
            }
        }

        const auto& target_index =
            section(
                compiled_project_section::
                    object_initialization_target_index);

        std::size_t indexed = 0;

        for (std::uint64_t index = 0;
             index <
                 target_index.count;
             ++index) {

            const auto* slot =
                target_index.data +
                static_cast<std::size_t>(
                    index) *
                    index_record_size;

            const auto fingerprint =
                read_u32(slot);

            const auto raw =
                read_u32(
                    slot + 4);

            if (raw == 0) {
                if (fingerprint != 0) {
                    return compiled_project_image_result::
                        invalid_image;
                }

                continue;
            }

            object_initialization_record value;

            if (raw >
                    initialization_count() ||
                !initialization_at(
                    raw - 1,
                    value)) {

                return compiled_project_image_result::
                    invalid_image;
            }

            const auto hash =
                link_target_hash(
                    value.target);

            if (fingerprint !=
                    identity_fingerprint(
                        hash) ||
                initialization_position(
                    value.target) !=
                    raw) {

                return compiled_project_image_result::
                    invalid_image;
            }

            ++indexed;
        }

        if (indexed !=
            initialization_count()) {

            return compiled_project_image_result::
                invalid_image;
        }
    }

    // Target uniqueness and lookup are validated against the persisted
    // O(1) link target index; cold audit performs no transient O(L) allocation.
    for (std::size_t index = 0;
         index <
            link_count_value;
         ++index) {

        const link_handle handle{
            static_cast<std::uint32_t>(
                index + 1)};

        link_record value;

        if (!link(
                handle,
                value)) {

            return compiled_project_image_result::
                invalid_image;
        }

        const auto endpoint_type =
            [this](
                object_endpoint endpoint,
                type_ref& output) noexcept {

                output = {};

                const auto object_handle_value =
                    find_object(
                        endpoint.object);

                object_entry object_value;

                if (!endpoint.object ||
                    endpoint.object.kind() !=
                        identity_kind::object ||
                    !object_handle_value ||
                    !object(
                        object_handle_value,
                        object_value) ||
                    !endpoint.member) {

                    return false;
                }

                if (endpoint.member.is_path()) {
                    endpoint_path_record path;

                    if (!endpoint_path(
                            endpoint.member.path(),
                            path) ||
                        path.root_type !=
                            object_value.type) {

                        return false;
                    }

                    output =
                        path.value_type;

                    return static_cast<bool>(
                        output);
                }

                auto object_type =
                    object_value.type;

                derived_type_record derived_value;

                while (derived(
                           object_type,
                           derived_value) &&
                       (derived_value.kind ==
                            derived_type_kind::const_qualified ||
                        derived_value.kind ==
                            derived_type_kind::volatile_qualified)) {

                    object_type =
                        derived_value.child;
                }

                if (object_type.kind() !=
                    type_ref_kind::named) {

                    return false;
                }

                type_handle record;
                type_entry record_entry;
                member_record member_value;

                if (!named(
                        object_type,
                        record) || !type(record, record_entry) ||
                    record_entry.kind != graph_type_kind::record ||
                    !member(
                        record,
                        endpoint.member.direct_member(),
                        member_value)) {

                    return false;
                }

                output =
                    member_value.type;

                return static_cast<bool>(
                    output);
            };

        type_ref source_type;
        type_ref target_type;

        if (!endpoint_type(
                value.source,
                source_type) ||
            !endpoint_type(
                value.target,
                target_type) ||
            !reference_binding_compatible(
                target_type,
                source_type)) {

            return compiled_project_image_result::
                invalid_image;
        }

        if (find_link_target(
                value.target) !=
            handle) {

            return compiled_project_image_result::
                invalid_image;
        }
    }

    const auto& assign_records =
        section(
            compiled_project_section::
                assign_records);

    const auto& assign_bytes =
        section(
            compiled_project_section::
                assign_bytes);

    std::uint64_t expected_assign_offset = 0;

    for (std::size_t index = 0;
         index <
            assign_count_value;
         ++index) {

        const auto* record =
            assign_records.data +
            index *
                assign_record_size;

        const auto source_offset =
            read_u32(record);

        const auto source_length =
            read_u32(
                record + 4);

        const auto target_offset =
            read_u32(
                record + 8);

        const auto target_length =
            read_u32(
                record + 12);

        std::string_view source;
        std::string_view target;
        file_id file;

        if (source_offset !=
                expected_assign_offset ||
            source_length == 0 ||
            target_offset !=
                source_offset +
                source_length ||
            target_length == 0 ||
            !assign(
                index,
                source,
                target) ||
            !assign_file(
                index,
                file)) {

            return compiled_project_image_result::
                invalid_image;
        }

        std::string_view path;
        file_kind kind;
        source_map_range range;

        if (!source_file(
                file,
                path,
                kind,
                range) ||
            kind != file_kind::assign) {

            return compiled_project_image_result::
                invalid_image;
        }

        expected_assign_offset =
            static_cast<std::uint64_t>(
                target_offset) +
            target_length;
    }

    if (expected_assign_offset !=
        assign_bytes.count) {

        return compiled_project_image_result::
            invalid_image;
    }

    return compiled_project_image_result::
        success;
}

compiled_project_image_result
compiled_project_layout::prepare_counts(
    const preparation_counts& counts,
    compiled_project_layout& output) noexcept {

    output = {};

    constexpr auto maximum_u32 =
        static_cast<std::uint64_t>(
            (std::numeric_limits<
                std::uint32_t>::max)());

    if (counts.identity_count == 0 ||
        counts.string_count >
            maximum_u32 ||
        counts.string_bytes_count >
            maximum_u32 ||
        counts.identity_count >
            identity_ref::maximum_slot ||
        counts.type_count >
            type_handle::maximum_slot ||
        counts.member_count >
            maximum_u32 ||
        counts.base_count >
            maximum_u32 ||
        counts.derived_count >
            type_ref::maximum_payload ||
        counts.object_count >
            object_handle::maximum_slot ||
        counts.object_construction_count >
            graph_object_construction_slot_mask ||
        counts.link_count >
            maximum_u32 ||
        counts.initialization_count >
            maximum_u32 ||
        counts.endpoint_path_count >
            endpoint_path_handle::
                maximum_slot ||
        counts.endpoint_path_step_count >
            maximum_u32 ||
        counts.assign_count >
            maximum_u32 ||
        counts.assign_bytes_count >
            maximum_u32 ||
        counts.source_contribution_count >
            maximum_u32 ||
        counts.source_file_count >
            maximum_u32 ||
        counts.source_path_bytes >
            maximum_u32) {

        return compiled_project_image_result::
            invalid_state;
    }

    const auto string_index_count =
        index_capacity(
            counts.string_count);

    const auto identity_index_count =
        index_capacity(
            counts.identity_count > 0
                ? counts.identity_count - 1
                : 0);

    const auto member_index_count =
        index_capacity(
            counts.member_count);

    const auto derived_index_count =
        index_capacity(
            counts.derived_count);

    const auto link_target_index_count = counts.shared_link_index_words
        ? counts.shared_link_index_words / 2
        : (counts.compact_link_index ? publish_link_index_capacity(counts.link_count) : index_capacity(counts.link_count));

    const auto initialization_target_index_count =
        index_capacity(
            counts.initialization_count);

    const auto endpoint_path_index_count =
        index_capacity(
            counts.endpoint_path_count);

    if (string_index_count == 0 ||
        identity_index_count == 0 ||
        member_index_count == 0 ||
        derived_index_count == 0 ||
        link_target_index_count == 0 ||
        initialization_target_index_count == 0 ||
        endpoint_path_index_count == 0) {

        return compiled_project_image_result::
            failed;
    }

    std::array<
        compiled_project_layout::section_record,
        compiled_project_directory_count>
        layout{{
            {
                compiled_project_section::string_core,
                string_core_size,
                counts.string_count,
            },
            {
                compiled_project_section::string_index,
                index_record_size,
                string_index_count,
            },
            {
                compiled_project_section::string_bytes,
                1,
                counts.string_bytes_count,
            },
            {
                compiled_project_section::identity_core,
                identity_core_size,
                counts.identity_count,
            },
            {
                compiled_project_section::identity_index,
                index_record_size,
                identity_index_count,
            },
            {
                compiled_project_section::types,
                type_record_size,
                counts.type_count,
            },
            {
                compiled_project_section::type_identities,
                type_identity_size,
                counts.type_count,
            },
            {
                compiled_project_section::members,
                member_record_size,
                counts.member_count,
            },
            {
                compiled_project_section::member_construction,
                construction_record_size,
                counts.member_count,
            },
            {
                compiled_project_section::derived_types,
                derived_record_size,
                counts.derived_count,
            },
            {
                compiled_project_section::objects,
                object_record_size,
                counts.object_count,
            },
            {
                compiled_project_section::object_identities,
                object_identity_size,
                counts.object_count,
            },
            {
                compiled_project_section::object_construction,
                construction_record_size,
                counts.object_construction_count,
            },
            {
                compiled_project_section::links,
                link_record_size,
                counts.link_count,
            },
            {
                compiled_project_section::graph_identity_index,
                graph_identity_record_size,
                counts.identity_count + 1,
            },
            {
                compiled_project_section::assign_records,
                assign_record_size,
                counts.assign_count,
            },
            {
                compiled_project_section::assign_bytes,
                1,
                counts.assign_bytes_count,
            },
            {
                compiled_project_section::assign_files,
                4,
                counts.assign_count,
            },
            {
                compiled_project_section::source_contributions,
                8,
                counts.source_contribution_count,
            },
            {
                compiled_project_section::source_roots,
                8,
                counts.source_file_count,
            },
            {
                compiled_project_section::source_files,
                20,
                counts.source_file_count,
            },
            {
                compiled_project_section::source_file_indices,
                4,
                counts.source_contribution_count,
            },
            {
                compiled_project_section::source_paths,
                1,
                counts.source_path_bytes,
            },
            {
                compiled_project_section::derived_index,
                index_record_size,
                derived_index_count,
            },
            {
                compiled_project_section::link_target_index,
                index_record_size,
                link_target_index_count,
            },
            {
                compiled_project_section::endpoint_paths,
                endpoint_path_record_size,
                counts.endpoint_path_count,
            },
            {
                compiled_project_section::endpoint_path_steps,
                endpoint_path_step_record_size,
                counts.endpoint_path_step_count,
            },
            {
                compiled_project_section::endpoint_path_index,
                index_record_size,
                endpoint_path_index_count,
            },
            {
                compiled_project_section::bases,
                base_record_size,
                counts.base_count,
            },
            {
                compiled_project_section::member_name_index,
                index_record_size,
                member_index_count,
            },
            {
                compiled_project_section::object_initializations,
                object_initialization_record_size,
                counts.initialization_count,
            },
            {
                compiled_project_section::object_initialization_target_index,
                index_record_size,
                initialization_target_index_count,
            },
            {compiled_project_section::constructor_defaults, 24, counts.constructor_default_count},
        }};

    std::uint64_t cursor =
        first_section_offset;

    for (auto& value :
         layout) {

        if (!align64(
                cursor,
                value.offset)) {

            return compiled_project_image_result::
                failed;
        }

        std::uint64_t bytes = 0;

        if (!multiply_u64(
                value.count,
                value.record_size,
                bytes) ||
            !add_u64(
                value.offset,
                bytes,
                cursor)) {

            return compiled_project_image_result::
                failed;
        }
    }

    if (cursor >
        (std::numeric_limits<
            std::size_t>::max)()) {

        return compiled_project_image_result::
            failed;
    }

    output.sections =
        layout;

    output.size_value =
        static_cast<std::size_t>(
            cursor);

    return compiled_project_image_result::
        success;
}

compiled_project_image_result
prepare_compiled_project_layout(
    const string_table& strings,
    const identity_space& identities,
    const graph& G,
    const assign_table& assigns,
    const file_context& files,
    const source_map& sources,
    compiled_project_layout& output, bool compact_link_index) noexcept {

    output = {};

    if (!sources.finalized() ||
        sources.file_entries().size() !=
            files.size() ||
        sources.root_entries().size() !=
            files.size() ||
        sources.file_index_entries().size() !=
            sources.contribution_entries().size() ||
        identities.size() == 0 ||
        G.type_entries().size() !=
            G.type_identity_entries().size() ||
        G.member_entries().size() !=
            G.member_construction_entries().size() ||
        G.object_entries().size() !=
            G.object_identity_entries().size() ||
        assigns.records().size() !=
            assigns.file_entries().size()) {

        return compiled_project_image_result::
            invalid_state;
    }

    std::uint64_t source_path_bytes = 0;

    for (std::size_t index = 0;
         index < files.size();
         ++index) {

        std::size_t length = 0;

        if (filesystem_path_utf8_size(
                files.path(
                    file_id{
                        static_cast<std::uint32_t>(
                            index + 1)}),
                length) !=
                filesystem_path_result::
                    success ||
            length >
                (std::numeric_limits<
                    std::uint32_t>::max)() ||
            source_path_bytes >
                (std::numeric_limits<
                    std::uint32_t>::max)() -
                    length) {

            return compiled_project_image_result::invalid_state;
        }

        source_path_bytes += length;
    }

    std::vector<std::uint32_t> shared_words;
    bool request_shared = false;
#ifdef _MSC_VER
    char shared_flag[8]{};
    std::size_t shared_flag_length = 0;
    request_shared = ::cw::server::production_publish::getenv_option_s(&shared_flag_length, shared_flag, sizeof(shared_flag),
                              "CW_EXPERIMENT_SHARED_LINK_INDEX") == 0 &&
                      shared_flag_length == 2 && shared_flag[0] == '1';
#else
    const auto* shared_flag = ::cw::server::production_publish::option("CW_EXPERIMENT_SHARED_LINK_INDEX");
    request_shared = shared_flag && shared_flag[0] == '1' && shared_flag[1] == '\0';
#endif
    // compact_link_index is the existing non-durable PUBLISH selector.
    if (compact_link_index && request_shared) {
        try {
            const auto objects = G.object_entries();
            const auto identities_by_object = G.object_identity_entries();
            const auto links = G.publish_link_entries();
            if (objects.size() > object_handle::maximum_slot || links.size() > link_handle::maximum_slot ||
                identities.size() > identity_ref::maximum_slot)
                return compiled_project_image_result::invalid_state;
            std::vector<std::uint32_t> owner_by_identity(identities.size() + 1, UINT32_MAX);
            for (std::size_t o = 0; o < objects.size(); ++o) {
                const auto id = identities_by_object[o];
                if (!id || id.kind() != identity_kind::object || id.slot() >= owner_by_identity.size() ||
                    owner_by_identity[id.slot()] != UINT32_MAX)
                    return compiled_project_image_result::invalid_state;
                owner_by_identity[id.slot()] = static_cast<std::uint32_t>(o);
            }
            const auto owner_of = [&](identity_ref who) noexcept -> std::uint32_t {
                if (!who || who.kind() != identity_kind::object || who.slot() >= owner_by_identity.size()) return UINT32_MAX;
                const auto o = owner_by_identity[who.slot()];
                return o < objects.size() && identities_by_object[o] == who ? o : UINT32_MAX;
            };
            const auto owner = [&](std::uint32_t h) noexcept -> std::uint32_t {
                const auto target = links[h - 1].target;
                return target.member ? owner_of(target.object) : UINT32_MAX;
            };
            bool built=false;
            if(G.native_links_active()) {
                const auto direct_enumerate=[&](auto&& dense_emit,auto&& range_emit){
                    return links.visit_target_runs([&](std::uint32_t first,auto records){
                        for(std::size_t i=0;i<records.size();++i){const auto target=records[i].target;
                            if(!target.member||!dense_emit(owner_of(target.object),first+static_cast<std::uint32_t>(i)+1,target.member.value()))return false;}
                        return true;
                    },[&](std::uint32_t first,identity_ref who,auto recipes){return range_emit(owner_of(who),first+1,recipes);});
                };
                built=shared_link_index_experiment::build_direct(static_cast<std::uint32_t>(objects.size()),
                    static_cast<std::uint32_t>(links.size()),direct_enumerate,
                    [&](std::uint32_t o){return objects[o].type.value();},
                    [](std::uint32_t){return true;},shared_words);
            } else {
                std::fprintf(stderr,"CW_RELEASE_INDEX_DENSE_FALLBACK requested=4 links=%llu\n",(unsigned long long)links.size());
                built=shared_link_index_experiment::build(static_cast<std::uint32_t>(objects.size()),
                    static_cast<std::uint32_t>(links.size()), owner,
                    [&](std::uint32_t h) { return links[h - 1].target.member.value(); },
                    [&](std::uint32_t o) { return objects[o].type.value(); },
                    [](std::uint32_t) { return true; }, shared_words);
            }
            if(!built)return compiled_project_image_result::invalid_state;
        } catch (...) { return compiled_project_image_result::failed; }
    }

    const compiled_project_layout::
        preparation_counts counts{
            static_cast<std::uint64_t>(
                strings.size()),
            static_cast<std::uint64_t>(
                strings.byte_size()),
            static_cast<std::uint64_t>(
                identities.size()),
            static_cast<std::uint64_t>(
                G.type_count()),
            static_cast<std::uint64_t>(
                G.member_count()),
            static_cast<std::uint64_t>(
                G.base_count()),
            static_cast<std::uint64_t>(
                G.derived_type_count()),
            static_cast<std::uint64_t>(
                G.object_count()),
            static_cast<std::uint64_t>(
                G.object_count()),
            static_cast<std::uint64_t>(
                G.link_count()),
            static_cast<std::uint64_t>(
                G.initialization_count()),
            static_cast<std::uint64_t>(
                G.endpoint_path_count()),
            static_cast<std::uint64_t>(
                G.endpoint_path_step_count()),
            static_cast<std::uint64_t>(
                assigns.size()),
            static_cast<std::uint64_t>(
                assigns.byte_size()),
            static_cast<std::uint64_t>(
                sources.contribution_entries().
                    size()),
            static_cast<std::uint64_t>(
                files.size()),
            source_path_bytes,
            G.constructor_defaults.entries().size(),
            compact_link_index,
            shared_words.size(),
        };

    const auto result = compiled_project_layout::prepare_counts(counts, output);
    if (result != compiled_project_image_result::success) return result;
    // V33 is eligible only for non-durable PUBLISH. The existing shared build
    // and its failure handling above are unchanged. Compare full layouts,
    // including alignment; on ties retain the original compact V32.
    if (!shared_words.empty()) {
        auto compact_counts = counts;
        compact_counts.shared_link_index_words = 0;
        compiled_project_layout compact_layout;
        const auto compact_result = compiled_project_layout::prepare_counts(compact_counts, compact_layout);
        if (compact_result != compiled_project_image_result::success) return compact_result;
        if (compact_layout.size() <= output.size()) {
            output = std::move(compact_layout);
        } else {
            output.shared_link_index_words = std::move(shared_words);
        }
    }
    return result;
}

compiled_project_image_result
encode_compiled_project_image(const string_table &strings,
                              const identity_space &identities,
                              const graph &G,
                              const assign_table &assigns,
                              const file_context &files,
                              const source_map &sources,
                              const compiled_project_layout &prepared_layout,
                              std::span<std::byte> output,
                              compiled_project_view* validated) noexcept {
    if (validated) validated->reset();

    if (prepared_layout.size() < first_section_offset || output.size() != prepared_layout.size()) {

        return compiled_project_image_result::
            invalid_state;
    }

    const auto& layout =
        prepared_layout.sections;

    std::fill(
        output.begin(),
        output.begin() +
            static_cast<std::ptrdiff_t>(
                first_section_offset),
        std::byte{0});

    std::uint64_t previous_end =
        first_section_offset;

    for (const auto& value : layout) {
        if (value.offset >
            previous_end) {

            std::fill(
                output.begin() +
                    static_cast<std::ptrdiff_t>(
                        previous_end),
                output.begin() +
                    static_cast<std::ptrdiff_t>(
                        value.offset),
                std::byte{0});
        }

        previous_end =
            value.offset +
            value.count *
                value.record_size;
    }

    const auto clear_section =
        [&](compiled_project_section kind) noexcept {
            const auto& value =
                layout[
                    section_index(
                        kind)];

            const auto begin =
                static_cast<std::size_t>(
                    value.offset);

            const auto size =
                static_cast<std::size_t>(
                    value.count *
                    value.record_size);

            std::fill(
                output.begin() +
                    static_cast<std::ptrdiff_t>(
                        begin),
                output.begin() +
                    static_cast<std::ptrdiff_t>(
                        begin + size),
                std::byte{0});
        };

    clear_section(
        compiled_project_section::
            string_index);

    clear_section(
        compiled_project_section::
            identity_index);

    clear_section(
        compiled_project_section::
            graph_identity_index);

    // One persisted construction cell is reserved per object WHERE.
    // Objects with construction_slot == 0 must keep that cell zero.
    clear_section(
        compiled_project_section::
            object_construction);

    clear_section(
        compiled_project_section::
            member_name_index);

    clear_section(
        compiled_project_section::
            derived_index);

    const bool shared = !prepared_layout.shared_link_index_words.empty();
    if (!shared) clear_section(
        compiled_project_section::
            link_target_index);

    clear_section(
        compiled_project_section::
            object_initialization_target_index);

    clear_section(
        compiled_project_section::
            endpoint_path_index);

    const auto count =
        [&](compiled_project_section kind) noexcept {
            return layout[
                section_index(
                    kind)].count;
        };

    const auto string_count =
        count(
            compiled_project_section::
                string_core);

    const auto identity_count =
        count(
            compiled_project_section::
                identity_core);

    const auto type_count =
        count(
            compiled_project_section::
                types);

    const auto member_count =
        count(
            compiled_project_section::
                members);

    const auto base_count =
        count(
            compiled_project_section::
                bases);

    const auto derived_count =
        count(
            compiled_project_section::
                derived_types);

    const auto object_count =
        count(
            compiled_project_section::
                objects);

    const auto link_count =
        count(
            compiled_project_section::
                links);

    const auto initialization_count =
        count(
            compiled_project_section::
                object_initializations);

    const auto endpoint_path_count =
        count(
            compiled_project_section::
                endpoint_paths);

    const auto endpoint_path_step_count =
        count(
            compiled_project_section::
                endpoint_path_steps);

    const auto assign_count =
        count(
            compiled_project_section::
                assign_records);

    const auto string_bytes_count =
        count(
            compiled_project_section::
                string_bytes);

    const auto assign_bytes_count =
        count(
            compiled_project_section::
                assign_bytes);

    const auto string_index_count =
        count(
            compiled_project_section::
                string_index);

    const auto identity_index_count =
        count(
            compiled_project_section::
                identity_index);

    const auto member_index_count =
        count(
            compiled_project_section::
                member_name_index);

    const auto derived_index_count =
        count(
            compiled_project_section::
                derived_index);

    const auto link_target_index_count =
        count(
            compiled_project_section::
                link_target_index);

    const auto initialization_target_index_count =
        count(
            compiled_project_section::
                object_initialization_target_index);

    const auto endpoint_path_index_count =
        count(
            compiled_project_section::
                endpoint_path_index);

    if (string_count !=
            strings.size() ||
        string_bytes_count !=
            strings.byte_size() ||
        identity_count !=
            identities.size() ||
        type_count !=
            G.type_count() ||
        member_count !=
            G.member_count() ||
        base_count !=
            G.base_count() ||
        derived_count !=
            G.derived_type_count() ||
        object_count !=
            G.object_count() ||
        count(
            compiled_project_section::
                object_construction) !=
            G.object_count() ||
        link_count !=
            G.link_count() ||
        initialization_count !=
            G.initialization_count() ||
        initialization_target_index_count !=
            index_capacity(
                initialization_count) ||
        endpoint_path_count !=
            G.endpoint_path_count() ||
        endpoint_path_step_count !=
            G.endpoint_path_step_count() ||
        assign_count !=
            assigns.size() ||
        assign_bytes_count !=
            assigns.byte_size() ||
        count(
            compiled_project_section::
                assign_files) !=
            assigns.file_entries().size() ||
        member_index_count !=
            index_capacity(
                member_count)) {

        return compiled_project_image_result::
            invalid_state;
    }

    auto* base =
        output.data();

    const auto section_data =
        [&](compiled_project_section kind)
        -> std::byte* {

        const auto index =
            section_index(kind);

        return index <
            layout.size()
            ? base +
                static_cast<std::size_t>(
                    layout[index].offset)
            : nullptr;
    };

    // Strings + persisted string lookup index.
    {
        const auto entries = G.constructor_defaults.entries();
        if (layout[section_index(compiled_project_section::constructor_defaults)].count != entries.size()) {
            return compiled_project_image_result::invalid_state;
        }
        auto* data = section_data(compiled_project_section::constructor_defaults);
        for (const auto& value : entries) {
            write_u32(data, value.owner.value()); write_u32(data + 4, value.path.value());
            write_u32(data + 8, value.value.low); write_u32(data + 12, value.value.high);
            write_u32(data + 16, value.value.operand);
            write_u32(data + 20, static_cast<std::uint32_t>(value.value.kind));
            data += 24;
        }
    }
    {
        auto* core =
            section_data(
                compiled_project_section::
                    string_core);

        auto* index =
            section_data(
                compiled_project_section::
                    string_index);

        auto* data =
            section_data(
                compiled_project_section::
                    string_bytes);

        std::uint32_t byte_offset = 0;

        const auto mask =
            string_index_count - 1;

        for (std::uint64_t slot = 1;
             slot <= string_count;
             ++slot) {

            const auto slot_value =
                static_cast<std::uint32_t>(
                    slot);

            const auto value =
                strings.spelling(
                    slot_value);

            auto* record =
                core +
                static_cast<std::size_t>(
                    slot - 1) *
                    string_core_size;

            write_u32(
                record,
                byte_offset);

            write_u32(
                record + 4,
                static_cast<std::uint32_t>(
                    value.size()));

            std::memcpy(
                data + byte_offset,
                value.data(),
                value.size());

            const auto cached_hash = strings.persisted_encoding_hash(slot_value);
            const auto hash = cached_hash != 0 ? cached_hash : string_hash(value);

            auto position =
                static_cast<std::uint64_t>(
                    hash) &
                mask;

            for (;;) {
                auto* index_record =
                    index +
                    static_cast<std::size_t>(
                        position) *
                        index_record_size;

                if (read_u32(
                        index_record + 4) == 0) {

                    write_u32(
                        index_record,
                        hash);

                    write_u32(
                        index_record + 4,
                        slot_value);

                    break;
                }

                position =
                    (position + 1) &
                    mask;
            }

            byte_offset +=
                static_cast<std::uint32_t>(
                    value.size());
        }

        if (byte_offset !=
            string_bytes_count) {

                return compiled_project_image_result::
                invalid_state;
        }
    }

    // Identities + persisted identity lookup index.
    {
        auto* core =
            section_data(
                compiled_project_section::
                    identity_core);

        auto* index =
            section_data(
                compiled_project_section::
                    identity_index);

        write_u32(
            core,
            identities.root().value());

        write_u32(
            core + 4,
            0);

        write_u32(
            core + 8,
            0);

        const auto mask =
            identity_index_count - 1;

        for (std::uint32_t slot = 2;
             slot <= identity_count;
             ++slot) {

            const auto identity =
                identities.at_slot(slot);

            identity_record value;

            if (!identity ||
                !identities.record(
                    identity,
                    value) ||
                !identities.contains(
                    value.parent) ||
                value.parent.slot() >=
                    slot ||
                !strings.contains(
                    value.name)) {

                        return compiled_project_image_result::
                    invalid_state;
            }

            auto* record =
                core +
                static_cast<std::size_t>(
                    slot - 1) *
                    identity_core_size;

            write_u32(
                record,
                identity.value());

            write_u32(
                record + 4,
                value.parent.value());

            write_u32(
                record + 8,
                value.name.value());

            const auto hash =
                identity_hash(
                    value.parent.value(),
                    value.name.value(),
                    static_cast<std::uint32_t>(
                        identity.kind()));

            const auto fingerprint =
                identity_fingerprint(hash);

            auto position =
                hash &
                mask;

            for (;;) {
                auto* index_record =
                    index +
                    static_cast<std::size_t>(
                        position) *
                        index_record_size;

                if (read_u32(
                        index_record + 4) == 0) {

                    write_u32(
                        index_record,
                        fingerprint);

                    write_u32(
                        index_record + 4,
                        identity.value());

                    break;
                }

                position =
                    (position + 1) &
                    mask;
            }
        }
    }

    const auto type_entries =
        G.type_entries();

    const auto type_identities =
        G.type_identity_entries();

    auto* graph_identity =
        section_data(
            compiled_project_section::
                graph_identity_index);

    // Types + dense identity->Graph location index.
    {
        auto* values =
            section_data(
                compiled_project_section::
                    types);

        auto* identities_out =
            section_data(
                compiled_project_section::
                    type_identities);

        for (std::size_t index = 0;
             index <
                type_entries.size();
             ++index) {

            const auto& value =
                type_entries[index];

            const auto identity =
                type_identities[index];

            if (!value.valid_kind() ||
                !valid_record_kind(
                    value.record_kind) ||
                (value.flags &
                    ~graph_type_flag_mask) != 0 ||
                (value.record_kind ==
                     graph_record_kind::union_type &&
                 (value.bases.count != 0 ||
                  value.polymorphic())) ||
                value.bases.begin >
                    G.base_entries().size() ||
                value.bases.count >
                    G.base_entries().size() -
                        value.bases.begin ||
                !identities.contains(identity) ||
                identity.kind() !=
                    identity_kind::type) {

                return compiled_project_image_result::
                    invalid_state;
            }

            auto* record =
                values +
                index *
                    type_record_size;

            write_u32(
                record,
                value.members.begin);

            write_u32(
                record + 4,
                value.members.count);

            write_u32(
                record + 8,
                value.bases.begin);

            write_u32(
                record + 12,
                value.bases.count);

            record[16] =
                static_cast<std::byte>(
                    static_cast<std::uint8_t>(
                        value.kind));

            record[17] =
                static_cast<std::byte>(
                    static_cast<std::uint8_t>(
                        value.record_kind));

            write_u16(
                record + 18,
                value.flags);

            write_u32(
                identities_out +
                    index *
                        type_identity_size,
                identity.value());

            auto* location =
                graph_identity +
                static_cast<std::size_t>(
                    identity.slot()) *
                    graph_identity_record_size;

            if (read_u32(location) != 0) {

                return compiled_project_image_result::
                    invalid_state;
            }

            write_u32(
                location,
                encode_graph_location(
                    1,
                    static_cast<std::uint32_t>(
                        index + 1)));
        }
    }

    // ABI-independent base relations. Physical base offsets remain
    // construction-only Runtime ABI layout state.
    {
        auto* bases_out =
            section_data(
                compiled_project_section::
                    bases);

        const auto base_entries =
            G.base_entries();

        for (std::size_t index = 0;
             index <
                base_entries.size();
             ++index) {

            const auto& value =
                base_entries[index];

            const auto base_type =
                G.find_type(
                    value.type);

            if (!value.type ||
                value.type.kind() !=
                    identity_kind::type ||
                !base_type ||
                !valid_member_access(
                    value.access) ||
                (value.flags &
                    ~graph_base_flag_mask) != 0 ||
                value.reserved != 0) {

                return compiled_project_image_result::
                    invalid_state;
            }

            auto* record =
                bases_out +
                index *
                    base_record_size;

            write_u32(
                record,
                value.type.value());

            record[4] =
                static_cast<std::byte>(
                    static_cast<std::uint8_t>(
                        value.access));

            record[5] =
                static_cast<std::byte>(
                    value.flags);

            write_u16(
                record + 6,
                0);
        }
    }

    // Members + construction sidecar.
    {
        auto* values =
            section_data(
                compiled_project_section::
                    members);

        auto* construction_out =
            section_data(
                compiled_project_section::
                    member_construction);

        const auto member_entries =
            G.member_entries();

        const auto construction =
            G.member_construction_entries();

        for (std::size_t index = 0;
             index <
                member_entries.size();
             ++index) {

            const auto& value =
                member_entries[index];

            const auto& initial =
                construction[index];

            if (!strings.contains(
                    value.name) ||
                !G.contains(
                    value.type) ||
                !valid_member_access(
                    value.access) ||
                !valid_construction(
                    initial)) {

                        return compiled_project_image_result::
                    invalid_state;
            }

            auto* record =
                values +
                index *
                    member_record_size;

            write_u32(
                record,
                value.name.value());

            write_u32(
                record + 4,
                value.type.value());

            write_u32(
                record + 8,
                static_cast<std::uint32_t>(
                    value.access));
            for (std::size_t byte = 0; byte < 3; ++byte)
                record[9 + byte] = static_cast<std::byte>(value.reserved[byte]);

            auto* initial_record =
                construction_out +
                index *
                    construction_record_size;

            write_u32(
                initial_record,
                initial.low);

            write_u32(
                initial_record + 4,
                initial.high);

            write_u32(
                initial_record + 8,
                initial.operand);

            write_u32(
                initial_record + 12,
                static_cast<std::uint32_t>(
                    initial.kind));
        }
    }

    // Persisted O(1) (type, member-name) lookup index. The payload stores
    // global member slot + 1 so zero remains the empty hash-table sentinel.
    {
        auto* index_out =
            section_data(
                compiled_project_section::
                    member_name_index);

        const auto member_entries =
            G.member_entries();

        const auto mask =
            member_index_count - 1;

        for (std::size_t type_index = 0;
             type_index <
                type_entries.size();
             ++type_index) {

            const auto& type_value =
                type_entries[
                    type_index];

            if (!type_value.defined()) {
                continue;
            }

            if (type_value.members.begin >
                    member_entries.size() ||
                type_value.members.count >
                    member_entries.size() -
                        type_value.members.begin) {

                return compiled_project_image_result::
                    invalid_state;
            }

            const auto type =
                G.find_type(
                    type_identities[
                        type_index]);

            if (!type) {
                return compiled_project_image_result::
                    invalid_state;
            }

            for (std::uint32_t local = 0;
                 local <
                    type_value.members.count;
                 ++local) {

                const auto global =
                    static_cast<std::size_t>(
                        type_value.members.begin) +
                    local;

                const auto& member_value =
                    member_entries[
                        global];

                const auto hash =
                    member_hash(
                        type,
                        member_value.name);

                const auto fingerprint =
                    identity_fingerprint(
                        hash);

                auto position =
                    hash &
                    mask;

                for (;;) {
                    auto* slot =
                        index_out +
                        static_cast<std::size_t>(
                            position) *
                            index_record_size;

                    const auto raw =
                        read_u32(
                            slot + 4);

                    if (raw == 0) {
                        write_u32(
                            slot,
                            fingerprint);

                        write_u32(
                            slot + 4,
                            static_cast<std::uint32_t>(
                                global + 1));

                        break;
                    }

                    if (read_u32(slot) ==
                            fingerprint) {

                        const auto existing_global =
                            static_cast<std::size_t>(
                                raw - 1);

                        if (existing_global >=
                                type_value.members.begin &&
                            existing_global <
                                static_cast<std::size_t>(
                                    type_value.members.begin) +
                                type_value.members.count &&
                            member_entries[
                                existing_global].name ==
                                    member_value.name) {

                            return compiled_project_image_result::
                                invalid_state;
                        }
                    }

                    position =
                        (position + 1) &
                        mask;
                }
            }
        }
    }

    // Derived type canonical slots + persisted canonical lookup index.
    {
        auto* values =
            section_data(
                compiled_project_section::
                    derived_types);

        auto* index_out =
            section_data(
                compiled_project_section::
                    derived_index);

        const auto derived =
            G.derived_type_entries();

        const auto mask =
            derived_index_count - 1;

        for (std::size_t index = 0;
             index <
                derived.size();
             ++index) {

            const auto& value =
                derived[index];

            if (!G.contains(
                    value.child) ||
                !valid_derived_kind(
                    value.kind) ||
                (value.child.kind() ==
                        type_ref_kind::derived &&
                 value.child.payload() >
                    index)) {

                        return compiled_project_image_result::
                    invalid_state;
            }

            auto* record =
                values +
                index *
                    derived_record_size;

            write_u64(
                record,
                value.payload);

            write_u32(
                record + 8,
                value.child.value());

            write_u32(
                record + 12,
                static_cast<std::uint32_t>(
                    value.kind));

            const auto type_raw =
                (static_cast<std::uint32_t>(
                     type_ref_kind::derived) << 30) |
                static_cast<std::uint32_t>(
                    index + 1);

            const auto hash =
                derived_hash(
                    value.child,
                    value.kind,
                    value.payload);

            auto position =
                hash &
                mask;

            for (;;) {
                auto* slot =
                    index_out +
                    static_cast<std::size_t>(
                        position) *
                        index_record_size;

                if (read_u32(
                        slot + 4) == 0) {

                    write_u32(
                        slot,
                        identity_fingerprint(
                            hash));

                    write_u32(
                        slot + 4,
                        type_raw);

                    break;
                }

                position =
                    (position + 1) &
                    mask;
            }
        }
    }

    // Objects + dense identity->Graph location index.
    {
        auto* values =
            section_data(
                compiled_project_section::
                    objects);

        auto* identities_out =
            section_data(
                compiled_project_section::
                    object_identities);

        const auto objects =
            G.object_entries();

        const auto object_identities =
            G.object_identity_entries();

        for (std::size_t index = 0;
             index <
                objects.size();
             ++index) {

            const auto& value =
                objects[index];

            const auto identity =
                object_identities[index];

            construction_value initial;

            const auto handle =
                G.object_at(index);

            if (!handle ||
                !G.contains(
                    value.type) ||
                !G.construction(
                    handle,
                    initial) ||
                (value.non_default_initializer() &&
                 (value.construction_slot() == 0 ||
                  initial.kind ==
                    construction_kind::member_binding ||
                  initial.kind ==
                    construction_kind::object_binding)) ||
                (!value.non_default_initializer() &&
                 (value.construction_slot() != 0 ||
                  initial != construction_value{})) ||
                !identities.contains(identity) ||
                identity.kind() !=
                    identity_kind::object) {

                        return compiled_project_image_result::
                    invalid_state;
            }

            auto* record =
                values +
                index *
                    object_record_size;

            write_u32(
                record,
                value.type.value());

            std::uint32_t persisted_state =
                value.state &
                graph_object_internal_static;

            if (value.non_default_initializer()) {
                persisted_state |=
                    graph_object_non_default_initializer |
                    static_cast<std::uint32_t>(
                        index + 1);
            }

            write_u32(
                record + 4,
                persisted_state);

            write_u32(
                identities_out +
                    index *
                        object_identity_size,
                identity.value());

            auto* location =
                graph_identity +
                static_cast<std::size_t>(
                    identity.slot()) *
                    graph_identity_record_size;

            if (read_u32(location) != 0) {
                        return compiled_project_image_result::
                    invalid_state;
            }

            write_u32(
                location,
                encode_graph_location(
                    2,
                    static_cast<std::uint32_t>(
                        index + 1)));
        }
    }

    {
        auto* values =
            section_data(
                compiled_project_section::
                    object_construction);

        const auto objects =
            G.object_entries();

        for (std::size_t index = 0;
             index < objects.size();
             ++index) {

            const auto handle =
                G.object_at(index);

            construction_value initial;

            if (!handle ||
                !G.construction(
                    handle,
                    initial)) {

                return compiled_project_image_result::
                    invalid_state;
            }

            if (!objects[index].
                    non_default_initializer()) {

                if (initial != construction_value{}) {
                    return compiled_project_image_result::invalid_state;
                }

                continue;
            }

            if (!valid_construction(initial) ||
                initial.kind == construction_kind::member_binding ||
                initial.kind == construction_kind::object_binding) {

                return compiled_project_image_result::invalid_state;
            }

            auto* record =
                values +
                index * construction_record_size;

            write_u32(record, initial.low);
            write_u32(record + 4, initial.high);
            write_u32(record + 8, initial.operand);
            write_u32(
                record + 12,
                static_cast<std::uint32_t>(initial.kind));
        }
    }


    // Canonical endpoint subobject paths + persisted lookup index.
    {
        auto* paths =
            section_data(
                compiled_project_section::
                    endpoint_paths);

        auto* steps_out =
            section_data(
                compiled_project_section::
                    endpoint_path_steps);

        auto* index_out =
            section_data(
                compiled_project_section::
                    endpoint_path_index);

        const auto path_entries =
            G.endpoint_path_entries();

        const auto step_entries =
            G.endpoint_path_step_entries();

        std::uint32_t expected_begin = 0;

        for (std::size_t index = 0;
             index <
                step_entries.size();
             ++index) {

            const auto& value =
                step_entries[index];

            if (!valid_endpoint_path_step_kind(
                    value.kind)) {

                return compiled_project_image_result::
                    invalid_state;
            }

            auto* record =
                steps_out +
                index *
                    endpoint_path_step_record_size;

            write_u64(
                record,
                value.value);

            record[8] =
                static_cast<std::byte>(
                    static_cast<std::uint8_t>(
                        value.kind));

            std::fill_n(
                record + 9,
                7,
                std::byte{0});
        }

        const auto mask =
            endpoint_path_index_count - 1;

        for (std::size_t index = 0;
             index <
                path_entries.size();
             ++index) {

            const auto& value =
                path_entries[index];

            if (value.steps.begin !=
                    expected_begin ||
                value.steps.begin >
                    step_entries.size() ||
                value.steps.count >
                    step_entries.size() -
                        value.steps.begin ||
                !G.contains(
                    value.root_type) ||
                !G.contains(
                    value.value_type)) {

                return compiled_project_image_result::
                    invalid_state;
            }

            auto* record =
                paths +
                index *
                    endpoint_path_record_size;

            write_u32(
                record,
                value.steps.begin);

            write_u32(
                record + 4,
                value.steps.count);

            write_u32(
                record + 8,
                value.root_type.value());

            write_u32(
                record + 12,
                value.value_type.value());

            const auto hash =
                endpoint_path_hash(
                    value.root_type,
                    [&step_entries](
                        std::size_t step,
                        endpoint_path_step& output) noexcept {
                        if (step >=
                            step_entries.size()) {

                            return false;
                        }

                        output =
                            step_entries[step];

                        return true;
                    },
                    value.steps.begin,
                    value.steps.count);

            if (hash == 0) {
                return compiled_project_image_result::
                    invalid_state;
            }

            auto position =
                hash &
                mask;

            for (;;) {
                auto* slot =
                    index_out +
                    static_cast<std::size_t>(
                        position) *
                        index_record_size;

                if (read_u32(
                        slot + 4) == 0) {

                    write_u32(
                        slot,
                        identity_fingerprint(
                            hash));

                    write_u32(
                        slot + 4,
                        static_cast<std::uint32_t>(
                            index + 1));

                    break;
                }

                position =
                    (position + 1) &
                    mask;
            }

            expected_begin +=
                value.steps.count;
        }

        if (expected_begin !=
            step_entries.size()) {

            return compiled_project_image_result::
                invalid_state;
        }
    }

    // Canonical final object init plus O(1) target lookup for validation and
    // future sparse BUILD baseline access.
    {
        auto* values =
            section_data(
                compiled_project_section::
                    object_initializations);

        auto* index_out =
            section_data(
                compiled_project_section::
                    object_initialization_target_index);

        const auto initializations =
            G.initialization_entries();

        const auto mask =
            initialization_target_index_count -
            1;

        for (std::size_t index = 0;
             index <
                 initializations.size();
             ++index) {

            const auto& value =
                initializations[index];

            auto* record =
                values +
                index *
                    object_initialization_record_size;

            write_u32(
                record,
                value.target.object.value());

            write_u32(
                record + 4,
                value.target.member.value());

            write_u32(
                record + 8,
                value.value.low);

            write_u32(
                record + 12,
                value.value.high);

            write_u32(
                record + 16,
                value.value.operand);

            write_u32(
                record + 20,
                static_cast<std::uint32_t>(
                    value.value.kind));

            const auto hash =
                link_target_hash(
                    value.target);

            auto position =
                hash &
                mask;

            for (;;) {
                auto* slot =
                    index_out +
                    static_cast<std::size_t>(
                        position) *
                        index_record_size;

                if (read_u32(
                        slot + 4) == 0) {

                    write_u32(
                        slot,
                        identity_fingerprint(
                            hash));

                    write_u32(
                        slot + 4,
                        static_cast<std::uint32_t>(
                            index + 1));

                    break;
                }

                position =
                    (position + 1) &
                    mask;
            }
        }
    }

    // Links preserve semantic endpoint identities and publish one persisted
    // target index; link_handle remains the dense physical link locator.
    {
        auto* values =
            section_data(
                compiled_project_section::
                    links);

        auto* index_out =
            section_data(
                compiled_project_section::
                    link_target_index);

        const auto links =
            G.publish_link_entries();

        if (shared) {
            const auto& words = prepared_layout.shared_link_index_words;
            if (words.size() != link_target_index_count * 2)
                return compiled_project_image_result::invalid_state;
            std::memcpy(index_out, words.data(), words.size() * sizeof(std::uint32_t));
        }
        const auto mask = link_target_index_count - 1;

        std::size_t index = 0;
        for (const auto value : links) {

            auto* record =
                values +
                index *
                    link_record_size;

            write_u32(
                record,
                value.source.object.value());

            write_u32(
                record + 4,
                value.source.member.value());

            write_u32(
                record + 8,
                value.target.object.value());

            write_u32(
                record + 12,
                value.target.member.value());

            ++index;
            if (shared) continue;
            const auto hash =
                link_target_hash(
                    value.target);

            auto position =
                hash &
                mask;

            for (;;) {
                auto* slot =
                    index_out +
                    static_cast<std::size_t>(
                        position) *
                        index_record_size;

                if (read_u32(
                        slot + 4) == 0) {

                    write_u32(
                        slot,
                        identity_fingerprint(
                            hash));

                    write_u32(
                        slot + 4,
                        static_cast<std::uint32_t>(
                            index));

                    break;
                }

                position =
                    (position + 1) &
                    mask;
            }
        }
    }

    // Assign remains raw user data, independent from string_id/identity_ref.
    {
        auto* records =
            section_data(
                compiled_project_section::
                    assign_records);

        auto* data =
            section_data(
                compiled_project_section::
                    assign_bytes);

        auto* files_out =
            section_data(
                compiled_project_section::
                    assign_files);

        std::uint32_t byte_offset = 0;
        std::size_t index = 0;

        for (const auto& value :
             assigns.records()) {

            const auto source =
                assigns.source(value);

            const auto target =
                assigns.target(value);

            const auto file =
                assigns.file(index);

            if (!file ||
                file.value() > files.size() ||
                files.kind(file) !=
                    file_kind::assign) {

                return compiled_project_image_result::
                    invalid_state;
            }

            auto* record =
                records +
                index *
                    assign_record_size;

            write_u32(
                record,
                byte_offset);

            write_u32(
                record + 4,
                static_cast<std::uint32_t>(
                    source.size()));

            std::memcpy(
                data + byte_offset,
                source.data(),
                source.size());

            byte_offset +=
                static_cast<std::uint32_t>(
                    source.size());

            write_u32(
                record + 8,
                byte_offset);

            write_u32(
                record + 12,
                static_cast<std::uint32_t>(
                    target.size()));

            std::memcpy(
                data + byte_offset,
                target.data(),
                target.size());

            byte_offset +=
                static_cast<std::uint32_t>(
                    target.size());

            write_u32(
                files_out +
                    index * 4,
                file.value());

            ++index;
        }

        if (byte_offset !=
            assign_bytes_count) {

                return compiled_project_image_result::
                invalid_state;
        }
    }

    if (!sources.finalized() || count(compiled_project_section::source_files) != files.size() ||
        count(compiled_project_section::source_roots) != sources.root_entries().size() ||
        count(compiled_project_section::source_contributions) !=
            sources.contribution_entries().size() ||
        count(compiled_project_section::source_file_indices) != sources.file_index_entries().size())
        return compiled_project_image_result::invalid_state;
    auto *contributions_data = section_data(compiled_project_section::source_contributions);
    for (std::size_t i = 0; i < sources.contribution_entries().size(); ++i) {
        auto c = sources.contribution_entries()[i];
        write_u32(contributions_data + i * 8, c.file.value());
        write_u32(contributions_data + i * 8 + 4, c.data.raw());
    }
    auto *roots_data = section_data(compiled_project_section::source_roots);
    for (std::size_t i = 0; i < sources.root_entries().size(); ++i) {
        auto r = sources.root_entries()[i];
        write_u32(roots_data + i * 8, r.begin);
        write_u32(roots_data + i * 8 + 4, r.count);
    }
    const auto write_indices = [&](compiled_project_section kind,
                                   std::span<const std::uint32_t> values) {
        auto *data = section_data(kind);
        for (std::size_t i = 0; i < values.size(); ++i)
            write_u32(data + i * 4, values[i]);
    };
    write_indices(compiled_project_section::source_file_indices, sources.file_index_entries());
    auto *file_data = section_data(compiled_project_section::source_files);
    auto *path_data = section_data(compiled_project_section::source_paths);
    std::size_t path_cursor = 0;
    for (std::size_t i = 0; i < files.size(); ++i) {
        const file_id file{static_cast<std::uint32_t>(i + 1)};
        std::size_t written = 0;
        if (filesystem_path_to_utf8(
                files.path(file),
                {reinterpret_cast<char *>(path_data) + path_cursor,
                 static_cast<std::size_t>(count(compiled_project_section::source_paths)) -
                     path_cursor},
                written) != filesystem_path_result::success)
            return compiled_project_image_result::invalid_state;
        auto *record = file_data + i * 20;
        write_u32(record, static_cast<std::uint32_t>(files.kind(file)));
        write_u32(record + 4, static_cast<std::uint32_t>(path_cursor));
        write_u32(record + 8, static_cast<std::uint32_t>(written));
        auto range = sources.file_entries()[i];
        write_u32(record + 12, range.begin);
        write_u32(record + 16, range.count);
        path_cursor += written;
    }
    if (path_cursor != count(compiled_project_section::source_paths))
        return compiled_project_image_result::invalid_state;

    // Per-section CRC belongs to this encoding, not to the layout.
    // Section payload CRCs are intentionally not generated. Sparse BUILD
    // must never rescan unchanged Graph payload solely to update a checksum.

    std::memcpy(
        base,
        image_magic.data(),
        image_magic.size());

    write_u32(base + 8, shared ? compiled_project_shared_format_version : compiled_project_format_version);

    write_u32(
        base + 12,
        endian_marker);

    write_u32(
        base + 16,
        compiled_project_header_size);

    write_u32(
        base + 20,
        compiled_project_directory_count);

    write_u32(
        base + 24,
        compiled_project_directory_entry_size);

    write_u32(
        base + 28,
        0);

    write_u64(
        base + 32,
        directory_offset);

    write_u64(
        base + 40,
        output.size());

    write_u64(
        base + header_string_count_offset,
        string_count);

    write_u64(
        base + header_identity_count_offset,
        identity_count);

    write_u64(
        base + header_type_count_offset,
        type_count);

    write_u64(
        base + header_object_count_offset,
        object_count);

    write_u64(
        base + header_link_count_offset,
        link_count);

    write_u64(
        base + header_assign_count_offset,
        assign_count);

    for (std::size_t index = 0;
         index < layout.size();
         ++index) {

        const auto& value =
            layout[index];

        auto* entry =
            base +
            directory_offset +
            index *
                compiled_project_directory_entry_size;

        write_u32(
            entry,
            static_cast<std::uint32_t>(
                value.kind));

        write_u32(
            entry + 4,
            value.record_size);

        write_u64(
            entry + 8,
            value.offset);

        write_u64(
            entry + 16,
            value.count);

        write_u64(
            entry + 24,
            0);
    }

    write_u64(
        base +
            header_directory_crc_offset,
        persistence_crc64(
            std::span<const std::byte>{
                base + directory_offset,
                directory_bytes}));

    std::array<
        std::byte,
        compiled_project_header_size>
        header{};

    std::memcpy(
        header.data(),
        base,
        header.size());

    write_u64(
        header.data() +
            header_crc_offset,
        0);

    write_u64(
        base +
            header_crc_offset,
        persistence_crc64(
            header));

    compiled_project_view validation;

    const auto bound =
        validation.bind(
            output);

    if (bound !=
        compiled_project_image_result::
            success) {

        return bound;
    }

    if (validated) *validated = validation;
    return compiled_project_image_result::
        success;
}


std::size_t compiled_project_view::source_file_count() const noexcept {
    return static_cast<std::size_t>(section(compiled_project_section::source_files).count);
}
std::size_t compiled_project_view::source_contribution_count() const noexcept {
    return static_cast<std::size_t>(section(compiled_project_section::source_contributions).count);
}
bool compiled_project_view::source_contribution(std::uint32_t index,
                                                source_contribution_record &output) const noexcept {
    output = {};
    const auto &values = section(compiled_project_section::source_contributions);
    if (!valid() || index >= values.count)
        return false;
    const auto *data = values.data + static_cast<std::size_t>(index) * 8;
    output = {file_id{read_u32(data)}, source_data_ref::from_raw(read_u32(data + 4))};
    return output.file && output.file.value() <= source_file_count() && output.data;
}
bool compiled_project_view::source_root(file_id root, source_map_range &output) const noexcept {
    output = {};
    const auto &values = section(compiled_project_section::source_roots);
    if (!valid() || !root || root.value() > values.count)
        return false;
    const auto *data = values.data + static_cast<std::size_t>(root.value() - 1) * 8;
    output = {read_u32(data), read_u32(data + 4)};
    const auto count = section(compiled_project_section::source_contributions).count;
    return output.begin <= count && output.count <= count - output.begin;
}
bool compiled_project_view::source_file(file_id file,
                                        std::string_view &path,
                                        file_kind &kind,
                                        source_map_range &output) const noexcept {
    path = {};
    output = {};
    kind = file_kind::project;
    const auto &values = section(compiled_project_section::source_files);
    if (!valid() || !file || file.value() > values.count)
        return false;
    const auto *data = values.data + static_cast<std::size_t>(file.value() - 1) * 20;
    const auto raw_kind = read_u32(data), offset = read_u32(data + 4), length = read_u32(data + 8);
    const auto &paths = section(compiled_project_section::source_paths);
    if (raw_kind > static_cast<std::uint32_t>(file_kind::assign) || length == 0 ||
        offset > paths.count || length > paths.count - offset)
        return false;
    kind = static_cast<file_kind>(raw_kind);
    path = {reinterpret_cast<const char *>(paths.data) + offset, length};
    output = {read_u32(data + 12), read_u32(data + 16)};
    const auto count = section(compiled_project_section::source_file_indices).count;
    return output.begin <= count && output.count <= count - output.begin;
}
bool compiled_project_view::source_file_index(std::uint32_t index,
                                              std::uint32_t &output) const noexcept {
    output = 0;
    const auto &values = section(compiled_project_section::source_file_indices);
    if (!valid() || index >= values.count)
        return false;
    output = read_u32(values.data + static_cast<std::size_t>(index) * 4);
    return output < source_contribution_count();
}
compiled_project_image_result compiled_project_view::verify_sources() const noexcept {

    if (!valid()) {
        return compiled_project_image_result::invalid_state;
    }

    constexpr auto invalid =
        compiled_project_image_result::invalid_image;

    try {
        const auto contribution_count =
            source_contribution_count();

        std::vector<bool> owned(contribution_count);
        std::vector<bool> physical(contribution_count);
        std::vector<file_kind> semantic_domains(
            contribution_count,
            file_kind::project);

        for (std::size_t index = 0;
             index < contribution_count;
             ++index) {

            source_contribution_record contribution;

            if (!source_contribution(
                    static_cast<std::uint32_t>(index),
                    contribution)) {

                return invalid;
            }

            file_kind semantic_domain =
                file_kind::project;

            if (contribution.data.kind() ==
                source_data_kind::link) {

                link_record entry;

                if (!link(
                        link_from_raw(
                            contribution.data.slot()),
                        entry)) {

                    return invalid;
                }

                semantic_domain =
                    file_kind::source;
            }
            else {
                const auto identity =
                    identity_at_slot(
                        contribution.data.slot());

                if (contribution.data.kind() ==
                    source_data_kind::object) {

                    object_entry entry;

                    if (!identity ||
                        identity.kind() !=
                            identity_kind::object ||
                        !object(
                            find_object(identity),
                            entry)) {

                        return invalid;
                    }

                    semantic_domain =
                        entry.internal_static()
                        ? file_kind::header
                        : file_kind::source;
                }
                else {
                    type_entry entry;

                    if (!identity ||
                        identity.kind() !=
                            identity_kind::type ||
                        !type(
                            find_type(identity),
                            entry) ||
                        (contribution.data.kind() ==
                                source_data_kind::
                                    type_definition &&
                         !entry.defined())) {

                        return invalid;
                    }

                    semantic_domain =
                        file_kind::header;
                }
            }

            std::string_view physical_path;
            file_kind physical_kind;
            source_map_range physical_range;

            const bool physical_found = source_file(
                contribution.file, physical_path, physical_kind, physical_range);
            // A Header relative binding is owned by a Source root but
            // originates in the Header that declares its default link.
            const bool physical_kind_matches = physical_found &&
                (physical_kind == semantic_domain ||
                 (contribution.data.kind() == source_data_kind::link &&
                  semantic_domain == file_kind::source &&
                  physical_kind == file_kind::header));
            if (!physical_kind_matches) {
                return invalid;
            }

            semantic_domains[index] =
                semantic_domain;
        }

        std::uint64_t path_cursor = 0;
        std::uint64_t file_cursor = 0;
        std::vector<std::uint64_t> root_semantics;

        for (std::size_t index = 0;
             index < source_file_count();
             ++index) {

            const file_id file{
                static_cast<std::uint32_t>(
                    index + 1)};

            source_map_range root_range;
            source_map_range file_range;
            std::string_view path;
            file_kind kind;

            if (!source_root(file, root_range) ||
                !source_file(file, path, kind, file_range)) {

                return invalid;
            }

            const auto* record =
                section(compiled_project_section::source_files).data +
                index * 20;

            if (read_u32(record + 4) != path_cursor ||
                file_range.begin != file_cursor) {

                return invalid;
            }

            path_cursor += path.size();
            file_cursor += file_range.count;

            std::filesystem::path native;

            if (filesystem_path_from_utf8(path, native) !=
                filesystem_path_result::success) {

                return invalid;
            }

            if ((root_range.count || file_range.count) &&
                kind != file_kind::header &&
                kind != file_kind::source) {

                return invalid;
            }

            root_semantics.clear();

            for (std::uint32_t offset = 0;
                 offset < root_range.count;
                 ++offset) {

                const auto contribution_index =
                    root_range.begin + offset;

                source_contribution_record contribution{};
                const bool in_range = contribution_index < contribution_count;
                const bool already_owned = in_range && owned[contribution_index];
                const bool contribution_found = in_range && !already_owned &&
                    source_contribution(contribution_index, contribution);
                // Source parsing can instantiate a Header template using the
                // active Source root. Do not permit ordinary Header types here.
                const bool source_owned_header_type = contribution_found &&
                    kind == file_kind::source &&
                    semantic_domains[contribution_index] == file_kind::header &&
                    (contribution.data.kind() == source_data_kind::type_definition ||
                     contribution.data.kind() == source_data_kind::type_declaration);
                bool source_owned_specialization = false;
                std::string_view source_owned_type_name;
                if (source_owned_header_type) {
                    const auto type_identity = identity_at_slot(contribution.data.slot());
                    source_owned_type_name = string(identity_name(type_identity));
                    const auto open = source_owned_type_name.find('<');
                    // The parser interns specialization names as Name<args>,
                    // in the same scope as the primary template identity.
                    if (open != std::string_view::npos && open != 0 &&
                        open + 2 < source_owned_type_name.size() &&
                        source_owned_type_name.back() == '>') {
                        std::size_t depth = 0;
                        bool balanced = true;
                        for (std::size_t pos = open; pos < source_owned_type_name.size(); ++pos) {
                            const auto ch = source_owned_type_name[pos];
                            if (ch == '<') ++depth;
                            else if (ch == '>') {
                                if (depth == 0 || (--depth == 0 && pos + 1 != source_owned_type_name.size())) {
                                    balanced = false;
                                    break;
                                }
                            }
                        }
                        if (balanced && depth == 0) {
                            const auto primary_name = find_string(source_owned_type_name.substr(0, open));
                            const auto primary = primary_name ? find_identity(
                                identity_parent(type_identity), primary_name, identity_kind::type) : identity_ref{};
                            source_owned_specialization = primary && !find_type(primary);
                        }
                    }
                }
                const bool domain_matches = contribution_found &&
                    (semantic_domains[contribution_index] == kind || source_owned_specialization);

                if (!domain_matches) {
                    return invalid;
                }

                owned[contribution_index] = true;

                const auto semantic =
                    contribution.data.kind() == source_data_kind::type_definition
                        ? contribution.data.slot()
                        : contribution.data.raw();

                root_semantics.push_back(
                    (std::uint64_t{contribution.file.value()} << 32) |
                    semantic);
            }

            // Uniqueness is independent of traversal order. A reusable flat
            // buffer avoids allocating one hash node per contribution.
            std::sort(root_semantics.begin(), root_semantics.end());
            if (std::adjacent_find(root_semantics.begin(), root_semantics.end()) !=
                root_semantics.end()) {
                return invalid;
            }

            for (std::uint32_t offset = 0;
                 offset < file_range.count;
                 ++offset) {

                std::uint32_t contribution_index = 0;
                source_contribution_record contribution;

                if (!source_file_index(
                        file_range.begin + offset,
                        contribution_index) ||
                    !source_contribution(
                        contribution_index,
                        contribution) ||
                    contribution.file != file ||
                    physical[contribution_index]) {

                    return invalid;
                }

                physical[contribution_index] = true;
            }
        }

        if (path_cursor !=
                section(compiled_project_section::source_paths).count ||
            file_cursor != contribution_count ||
            std::find(owned.begin(), owned.end(), false) != owned.end() ||
            std::find(physical.begin(), physical.end(), false) != physical.end()) {

            return invalid;
        }

        return compiled_project_image_result::success;
    }
    catch (...) {
        return compiled_project_image_result::failed;
    }
}

} // namespace cw::server
