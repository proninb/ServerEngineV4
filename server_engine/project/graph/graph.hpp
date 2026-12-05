/*
 * Final compiled semantic Graph.
 *
 * graph owns one complete dense G. It has no persisted baseline, BUILD patch,
 * tombstone, lineage-overlay, or invalidation state. PUBLISH/REBUILD
 * Parser/Semantic writes it directly; incremental BUILD state lives in
 * graph_delta.
 */
#pragma once

#include "construction_value.hpp"
#include "constructor_defaults.hpp"
#include "link_handle.hpp"
#include "native_link_store.hpp"
#include "member_index.hpp"
#include "object_handle.hpp"
#include "type_handle.hpp"
#include "type_ref.hpp"
#include "../semantic/identity.hpp"
#include "../../server_status.hpp"
#include "../../string_id.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <vector>

namespace cw::server {

struct graph_range final {
    std::uint32_t begin = 0;
    std::uint32_t count = 0;
};

static_assert(sizeof(graph_range) == 8);

class endpoint_path_handle final {
public:
    constexpr endpoint_path_handle() noexcept = default;

    [[nodiscard]] constexpr std::uint32_t value() const noexcept {
        return slot;
    }

    [[nodiscard]] constexpr bool valid() const noexcept {
        return slot != 0 &&
            slot <= maximum_slot;
    }

    [[nodiscard]] explicit constexpr operator bool() const noexcept {
        return valid();
    }

    friend constexpr bool operator==(
        endpoint_path_handle,
        endpoint_path_handle) noexcept = default;

    static constexpr std::uint32_t maximum_slot =
        0x3fffffffu;

private:
    explicit constexpr endpoint_path_handle(
        std::uint32_t value) noexcept
        : slot(value) {
    }

    std::uint32_t slot = 0;

    friend class graph;
    friend class graph_delta;
    friend class compiled_project_view;
    friend class endpoint_ref;
};

static_assert(sizeof(endpoint_path_handle) == 4);
static_assert(std::is_trivially_copyable_v<endpoint_path_handle>);

class endpoint_ref final {
public:
    constexpr endpoint_ref() noexcept = default;

    constexpr endpoint_ref(
        member_index member) noexcept
        : raw(member &&
                  member.value() <=
                      payload_mask
              ? member.value()
              : invalid_value) {
    }

    [[nodiscard]] static constexpr endpoint_ref from_path(
        endpoint_path_handle path) noexcept {

        return path
            ? endpoint_ref{
                path_tag |
                path.value()}
            : endpoint_ref{};
    }

    [[nodiscard]] static constexpr endpoint_ref from_raw(
        std::uint32_t value) noexcept {

        const endpoint_ref result{value};

        return result.valid()
            ? result
            : endpoint_ref{};
    }

    [[nodiscard]] constexpr bool is_member() const noexcept {
        return (raw & kind_mask) == 0;
    }

    [[nodiscard]] constexpr bool is_path() const noexcept {
        return (raw & kind_mask) ==
                path_tag &&
            (raw & payload_mask) != 0;
    }

    [[nodiscard]] constexpr bool valid() const noexcept {
        return is_member() ||
            is_path();
    }

    [[nodiscard]] explicit constexpr operator bool() const noexcept {
        return valid();
    }

    [[nodiscard]] constexpr std::uint32_t value() const noexcept {
        return raw;
    }

    [[nodiscard]] constexpr member_index direct_member() const noexcept {
        return is_member()
            ? member_index{raw}
            : member_index{};
    }

    [[nodiscard]] constexpr operator member_index() const noexcept {
        return direct_member();
    }

    [[nodiscard]] constexpr endpoint_path_handle path() const noexcept {
        return is_path()
            ? endpoint_path_handle{
                raw & payload_mask}
            : endpoint_path_handle{};
    }

    friend constexpr bool operator==(
        endpoint_ref,
        endpoint_ref) noexcept = default;

private:
    static constexpr std::uint32_t kind_mask =
        0xc0000000u;

    static constexpr std::uint32_t path_tag =
        0x40000000u;

    static constexpr std::uint32_t payload_mask =
        0x3fffffffu;

    static constexpr std::uint32_t invalid_value =
        0xffffffffu;

    explicit constexpr endpoint_ref(
        std::uint32_t value) noexcept
        : raw(value) {
    }

    std::uint32_t raw = invalid_value;

    friend class compiled_project_view;
};

static_assert(sizeof(endpoint_ref) == 4);
static_assert(std::is_trivially_copyable_v<endpoint_ref>);

enum class endpoint_path_step_kind : std::uint8_t {
    member = 1,
    array_index = 2,
    base = 3,
    dereference = 4,
};

struct endpoint_path_step final {
    std::uint64_t value = 0;
    endpoint_path_step_kind kind =
        endpoint_path_step_kind::member;
    std::uint8_t reserved[7]{};

    friend constexpr bool operator==(
        const endpoint_path_step&,
        const endpoint_path_step&) noexcept = default;
};

static_assert(sizeof(endpoint_path_step) == 16);
static_assert(std::is_trivially_copyable_v<endpoint_path_step>);

struct endpoint_path_record final {
    graph_range steps;
    type_ref root_type{};
    type_ref value_type{};
};

static_assert(sizeof(endpoint_path_record) == 16);
static_assert(std::is_trivially_copyable_v<endpoint_path_record>);

enum class graph_type_kind : std::uint8_t {
    record = 1,
    intrinsic_alias = 2,
    enumeration = 3,
    nominal_scalar = 4,
};

enum class graph_record_kind : std::uint8_t {
    struct_type = 1,
    class_type = 2,
    union_type = 3,
};

enum class graph_member_access : std::uint8_t {
    public_access = 1,
    protected_access = 2,
    private_access = 3,
};

inline constexpr std::uint8_t graph_base_virtual =
    0x01u;

inline constexpr std::uint8_t graph_base_flag_mask =
    graph_base_virtual;

struct base_record final {
    identity_ref type{};
    graph_member_access access =
        graph_member_access::public_access;
    std::uint8_t flags = 0;
    std::uint16_t reserved = 0;

    [[nodiscard]] constexpr bool virtual_base() const noexcept {
        return (flags & graph_base_virtual) != 0;
    }
};

static_assert(sizeof(base_record) == 8);
static_assert(std::is_trivially_copyable_v<base_record>);

inline constexpr std::uint16_t graph_type_defined =
    0x0001u;

inline constexpr std::uint16_t graph_type_polymorphic =
    0x0002u;

inline constexpr std::uint16_t graph_enum_scoped = 0x0004u;
inline constexpr std::uint16_t graph_enum_fixed = 0x0008u;
inline constexpr std::uint16_t graph_enum_body = 0x0010u;

inline constexpr std::uint16_t graph_type_flag_mask =
    graph_type_defined |
    graph_type_polymorphic | graph_enum_scoped | graph_enum_fixed | graph_enum_body | 0xffe0u;

struct type_entry final {
    graph_range members;
    graph_range bases;
    graph_type_kind kind =
        graph_type_kind::record;
    graph_record_kind record_kind =
        graph_record_kind::struct_type;
    std::uint16_t flags = 0;

    [[nodiscard]] constexpr bool defined() const noexcept {
        return (flags & graph_type_defined) != 0;
    }

    [[nodiscard]] constexpr bool polymorphic() const noexcept {
        return kind == graph_type_kind::record && (flags & graph_type_polymorphic) != 0;
    }

    [[nodiscard]] constexpr intrinsic_type storage_intrinsic() const noexcept {
        return scalar_named() ? static_cast<intrinsic_type>(flags >> 8) : intrinsic_type::none;
    }

    [[nodiscard]] constexpr intrinsic_type alias_intrinsic() const noexcept {
        return kind == graph_type_kind::intrinsic_alias ? storage_intrinsic() : intrinsic_type::none;
    }

    [[nodiscard]] constexpr intrinsic_type enum_underlying() const noexcept {
        return kind == graph_type_kind::enumeration ? storage_intrinsic() : intrinsic_type::none;
    }

    [[nodiscard]] constexpr bool scalar_named() const noexcept {
        return kind == graph_type_kind::intrinsic_alias || kind == graph_type_kind::enumeration ||
            kind == graph_type_kind::nominal_scalar;
    }

    // A record stores the one-based local member index in its otherwise unused flags.
    [[nodiscard]] constexpr std::uint16_t index_member_slot() const noexcept {
        return kind == graph_type_kind::record ? static_cast<std::uint16_t>(flags >> 2) : 0;
    }

    [[nodiscard]] constexpr bool valid_kind() const noexcept {
        if (kind == graph_type_kind::enumeration)
            return defined() && !(flags & graph_type_polymorphic) && bases.count == 0 &&
                record_kind == graph_record_kind::struct_type &&
                ((flags & graph_enum_body) || ((flags & graph_enum_fixed) && members.count == 0)) &&
                (!(flags & graph_enum_scoped) || (flags & graph_enum_fixed)) &&
                enum_underlying() >= intrinsic_type::bool_type &&
                enum_underlying() <= intrinsic_type::unsigned_long_long;
        return kind == graph_type_kind::record ?
            (index_member_slot() == 0 || (defined() && record_kind != graph_record_kind::union_type &&
                index_member_slot() <= members.count)) :
            (kind == graph_type_kind::intrinsic_alias || kind == graph_type_kind::nominal_scalar) && defined() &&
            (flags & 0x00feu) == 0 &&
            members.count == 0 && bases.count == 0 &&
            storage_intrinsic() >= intrinsic_type::bool_type && storage_intrinsic() <= intrinsic_type::long_double_type;
    }
};

static_assert(sizeof(type_entry) == 20);
static_assert(std::is_trivially_copyable_v<type_entry>);

struct member_record final {
    string_id name{};
    type_ref type{};
    graph_member_access access =
        graph_member_access::public_access;
    std::uint8_t reserved[3]{};
};

static_assert(sizeof(member_record) == 12);
static_assert(std::is_trivially_copyable_v<member_record>);

inline constexpr std::uint32_t graph_object_construction_slot_mask =
    0x3fffffffu;

inline constexpr std::uint32_t graph_object_non_default_initializer =
    0x40000000u;

inline constexpr std::uint32_t graph_object_internal_static =
    0x80000000u;

inline constexpr std::uint32_t graph_object_flag_mask =
    graph_object_non_default_initializer |
    graph_object_internal_static;

struct object_entry final {
    type_ref type{};
    std::uint32_t state = 0;

    [[nodiscard]] constexpr bool non_default_initializer() const noexcept {
        return (state & graph_object_non_default_initializer) != 0;
    }

    [[nodiscard]] constexpr bool internal_static() const noexcept {
        return (state & graph_object_internal_static) != 0;
    }

    [[nodiscard]] constexpr std::uint32_t construction_slot() const noexcept {
        return state & graph_object_construction_slot_mask;
    }
};

static_assert(sizeof(object_entry) == 8);
static_assert(std::is_trivially_copyable_v<object_entry>);

struct object_endpoint final {
    identity_ref object{};
    endpoint_ref member{};

    friend constexpr bool operator==(
        const object_endpoint&,
        const object_endpoint&) noexcept = default;
};

static_assert(sizeof(object_endpoint) == 8);

struct link_record final {
    object_endpoint source{};
    object_endpoint target{};
};

static_assert(sizeof(link_record) == 16);
static_assert(std::is_trivially_copyable_v<link_record>);

// Canonical instance-specific initialization owned by one object subobject.
// G retains only the final explicit init for a target; type/member defaults
// remain independently stored in member_construction.
struct object_initialization_record final {
    object_endpoint target{};
    construction_value value{};
};

static_assert(sizeof(object_initialization_record) == 24);
static_assert(std::is_trivially_copyable_v<object_initialization_record>);

// Transient producer result, never stored in G or persisted. Slots are zero-based
// initialization_entries() indices, stable for append/replacement. Discard them
// across reset, rebuild or any operation that removes/reorders initializations.
struct initialization_apply_result final {
    static constexpr std::uint32_t invalid_slot = 0xffffffffu;
    std::uint32_t slot = invalid_slot;
    bool existed = false;
    bool applied = false;
};
using initialization_decision = server_status (*)(
    void* context, std::uint32_t slot, bool exists, bool& accept) noexcept;

// Owns one complete semantic G. Member construction is dense per member; object
// construction is sparse cold storage addressed from the compact object state.
#ifdef CW_RESOLVED_G_01
namespace resolved_g01 { struct access; }
#endif
class graph final {
#ifdef CW_RESOLVED_G_01
    friend struct resolved_g01::access;
#endif
public:
    constructor_default_table constructor_defaults;
    graph() = default;

    graph(const graph&) = delete;
    graph& operator=(const graph&) = delete;

    graph(graph&&) noexcept = default;
    graph& operator=(graph&&) noexcept = default;

    // Enum ranges address name/value metadata in the dense member columns,
    // not fields in an instance. Scalar ABI consumers must skip these ranges.
    [[nodiscard]] server_status define_enum(identity_ref identity,
        intrinsic_type underlying, bool scoped, bool fixed, bool body,
        std::span<const member_record> names,
        std::span<const construction_value> values, type_handle& output) noexcept;

    [[nodiscard]] std::span<const type_handle> enum_types() const noexcept { return enum_handles; }

    [[nodiscard]] bool type(type_handle handle, type_entry& output) const noexcept {
        const auto* entry = find(handle);
        if (!entry) return false;
        output = *entry;
        return true;
    }

    // nominal=true retains a distinct scalar identity; false preserves typedef folding.
    [[nodiscard]] server_status define_intrinsic_alias(identity_ref identity, intrinsic_type intrinsic, type_handle& output, bool nominal = false) noexcept;

    [[nodiscard]] server_status declare_record(
        identity_ref identity,
        graph_record_kind kind,
        type_handle& output) noexcept;

    [[nodiscard]] server_status define_record(
        type_handle type,
        graph_record_kind kind,
        std::span<const member_record> definition,
        std::span<const construction_value> construction = {},
        std::span<const base_record> bases = {},
        bool declares_virtual = false) noexcept;

    // Parser-resolved producer contract. Source-language member construction
    // compatibility has already been checked; Graph owns storage/conflicts.
    [[nodiscard]] server_status define_resolved_record(
        type_handle type,
        graph_record_kind kind,
        std::span<const member_record> definition,
        std::span<const construction_value> construction = {},
        std::span<const base_record> bases = {},
        bool declares_virtual = false, std::uint16_t index_member_slot = 0) noexcept;

    [[nodiscard]] server_status add_object(
        identity_ref identity,
        type_ref type,
        object_handle& output,
        std::uint32_t flags = 0,
        construction_value construction = {}) noexcept;

    [[nodiscard]] server_status add_resolved_object(
        identity_ref identity,
        type_ref type,
        object_handle& output,
        std::uint32_t flags = 0,
        construction_value construction = {}) noexcept;

    // SOURCE-V2-SINGLE-PASS-STRICT-01: complete a preceding extern declaration
    // in the SAME object WHERE. The provisional object has state==0.
    [[nodiscard]] server_status complete_resolved_extern_object(
        identity_ref identity, type_ref type, object_handle& output,
        std::uint32_t flags = 0,
        construction_value construction = {}) noexcept;

    // Deferred-header-only producer contract: unique targets, no index consumers until finish.
    [[nodiscard]] server_status append_unindexed_default_link(
        object_endpoint source, object_endpoint target, link_handle& output) noexcept;
    [[nodiscard]] server_status finish_default_link_batch(std::size_t before) noexcept;
    // Full PUBLISH only: default-link CSR is the last target-index consumer.
    void configure_publish_default_links() noexcept;
    bool publish_batch_reserve_enabled() const noexcept { return publish_index_elide; }
    bool publish_direct_materialization_enabled() const noexcept { return publish_index_elide; }
    [[nodiscard]] server_status append_validated_default_range(
        std::span<const link_record> records, std::size_t& before) noexcept;
    bool reserve_publish_default_links(std::size_t extra) noexcept;
    void abort_default_link_batch(std::size_t before) noexcept;

    // Caller proved the immutable endpoint recipe in a successful checked append.
    [[nodiscard]] server_status append_validated_unindexed_default_link(
        object_endpoint source, object_endpoint target, link_handle& output) noexcept;
    [[nodiscard]] server_status add_link(
        object_endpoint source,
        object_endpoint target,
        link_handle& output) noexcept;

    [[nodiscard]] server_status add_initialization(
        object_endpoint target,
        construction_value value,
        bool& replaced) noexcept;

    // Parser producer contract: endpoints and value compatibility were checked
    // against the immutable Type domain. Conflict handling remains in Graph.
    [[nodiscard]] server_status add_resolved_link(
        object_endpoint source, object_endpoint target, link_handle& output) noexcept;
    // SOURCE-V2-UNIT-BIND-01: Source producer may rebind the same target.
    // Existing link handle (WHERE) is preserved; other producers stay strict.
    [[nodiscard]] server_status rebind_resolved_link(
        object_endpoint source, object_endpoint target,
        link_handle& output, bool& replaced) noexcept;
    [[nodiscard]] link_handle link_at_target(object_endpoint target) const noexcept {
        return find_link_target(target);
    }
    [[nodiscard]] server_status add_resolved_initialization(
        object_endpoint target, type_ref target_type,
        construction_value value, bool& replaced) noexcept;

    // One target-index lookup; decision runs BEFORE replacement. The producer
    // owns policy/scratch and must not mutate/reenter G from the callback.
    // New-slot capacity is prepared before decision; rejection appends no entry
    // (reserved capacity may grow). Input uses the resolved/normalized contract
    // as add_resolved_initialization(). No Source-specific state enters G.
    [[nodiscard]] server_status apply_resolved_initialization(
        object_endpoint target, type_ref target_type, construction_value value,
        initialization_decision decision, void* context,
        initialization_apply_result& output) noexcept;

    [[nodiscard]] bool initialization(
        object_endpoint target,
        object_initialization_record& output) const noexcept;

    // Ordered, already resolved scalar records; replacements keep their slots.
    [[nodiscard]] server_status add_resolved_initializations(
        type_ref target_type, std::span<const object_initialization_record> records,
        bool& any_replaced) noexcept;

    [[nodiscard]] type_ref intrinsic(
        intrinsic_type type) const noexcept;

    [[nodiscard]] type_ref named(
        identity_ref identity) const noexcept;

    [[nodiscard]] type_ref named(
        type_handle type) const noexcept;

    [[nodiscard]] server_status derive(
        type_ref child,
        derived_type_kind kind,
        std::uint64_t payload,
        type_ref& output) noexcept;

    // Parser has already rejected illegal declarator compositions.
    [[nodiscard]] server_status derive_resolved(
        type_ref child,
        derived_type_kind kind,
        std::uint64_t payload,
        type_ref& output) noexcept;

    [[nodiscard]] server_status intern_endpoint_path(
        type_ref root_type,
        std::span<const endpoint_path_step> steps,
        endpoint_path_handle& output,
        type_ref* value_type = nullptr) noexcept;

    // Producer contract: the caller has checked each step while traversing the
    // immutable Type domain. Commit that resolved path without a second walk.
    [[nodiscard]] server_status intern_resolved_endpoint_path(
        type_ref root_type, std::span<const endpoint_path_step> steps,
        type_ref resolved_type, endpoint_path_handle& output) noexcept;

    [[nodiscard]] bool endpoint_path(
        endpoint_path_handle path,
        endpoint_path_record& output) const noexcept;

    [[nodiscard]] std::span<const endpoint_path_step>
    endpoint_path_steps(
        endpoint_path_handle path) const noexcept;

    [[nodiscard]] bool contains(
        type_handle type) const noexcept;

    [[nodiscard]] bool contains(
        object_handle object) const noexcept;

    [[nodiscard]] bool contains(
        link_handle link) const noexcept;

    [[nodiscard]] bool contains(
        type_ref type) const noexcept;

    [[nodiscard]] const type_entry* find(
        type_handle type) const noexcept;

    [[nodiscard]] const object_entry* find(
        object_handle object) const noexcept;

    [[nodiscard]] const link_record* find(
        link_handle link) const noexcept;

    [[nodiscard]] type_handle find_type(
        identity_ref identity) const noexcept;

    [[nodiscard]] object_handle find_object(
        identity_ref identity) const noexcept;

    [[nodiscard]] identity_ref identity(
        type_handle type) const noexcept;

    [[nodiscard]] identity_ref identity(
        object_handle object) const noexcept;

    [[nodiscard]] std::span<const base_record> bases(
        type_handle type) const noexcept;

    [[nodiscard]] bool polymorphic(
        type_handle type) const noexcept;

    [[nodiscard]] std::span<const member_record> members(
        type_handle type) const noexcept;

    [[nodiscard]] member_index find_member(
        type_handle type,
        string_id name) const noexcept;

    // Benchmark/profile-only lookup. Production callers use find_member().
    // probes counts occupied/empty hash slots inspected by this lookup.
    [[nodiscard]] member_index find_member_profiled(
        type_handle type,
        string_id name,
        std::uint32_t& probes) const noexcept;

    [[nodiscard]] const member_record* member(
        type_handle type,
        member_index member) const noexcept;

    [[nodiscard]] const construction_value* construction(
        type_handle type,
        member_index member) const noexcept;

    [[nodiscard]] bool construction(
        object_handle object,
        construction_value& output) const noexcept;

    [[nodiscard]] object_handle object_at(
        std::size_t index) const noexcept {

        return index < objects.size()
            ? object_handle{
                static_cast<std::uint32_t>(
                    index + 1)}
            : object_handle{};
    }

    [[nodiscard]] bool intrinsic(
        type_ref type,
        intrinsic_type& output) const noexcept;

    [[nodiscard]] bool named(
        type_ref type,
        type_handle& output) const noexcept;

    [[nodiscard]] bool derived(
        type_ref type,
        derived_type_record& output) const noexcept;

    [[nodiscard]] std::size_t type_count() const noexcept {
        return types.size();
    }

    [[nodiscard]] std::size_t member_count() const noexcept {
        return member_records.size();
    }

    [[nodiscard]] std::size_t base_count() const noexcept {
        return base_records.size();
    }

    [[nodiscard]] std::size_t object_count() const noexcept {
        return objects.size();
    }

    [[nodiscard]] std::size_t link_count() const noexcept {
        return links.size();
    }

    [[nodiscard]] std::size_t initialization_count() const noexcept {
        return object_initializations.size();
    }

    [[nodiscard]] std::size_t derived_type_count() const noexcept {
        return derived_types.size();
    }

    [[nodiscard]] std::size_t endpoint_path_count() const noexcept {
        return endpoint_paths.size();
    }

    [[nodiscard]] std::size_t endpoint_path_step_count() const noexcept {
        return endpoint_path_step_values.size();
    }

    [[nodiscard]] std::span<const type_entry>
    type_entries() const noexcept {
        return types;
    }

    [[nodiscard]] std::span<const identity_ref>
    type_identity_entries() const noexcept {
        return type_identities;
    }

    [[nodiscard]] std::span<const base_record>
    base_entries() const noexcept {
        return base_records;
    }

    [[nodiscard]] std::span<const member_record>
    member_entries() const noexcept {
        return member_records;
    }

    [[nodiscard]] std::span<const construction_value>
    member_construction_entries() const noexcept {
        return member_construction;
    }

    [[nodiscard]] std::span<const object_entry>
    object_entries() const noexcept {
        return objects;
    }

    [[nodiscard]] std::span<const identity_ref>
    object_identity_entries() const noexcept {
        return object_identities;
    }

    [[nodiscard]] std::span<const construction_value>
    object_construction_entries() const noexcept {
        return object_construction;
    }

    [[nodiscard]] std::span<const link_record>
    link_entries() const noexcept {
        return links.dense_entries();
    }
    // Only the full-image PUBLISH consumers may use this logical range.
    [[nodiscard]] auto publish_link_entries() const noexcept { return links.entries(); }
    [[nodiscard]] bool native_links_active() const noexcept { return links.native(); }
    [[nodiscard]] bool native_links_allowed() const noexcept { return publish_index_elide && !publish_index_sealed; }
    [[nodiscard]] server_status begin_native_links() noexcept;
    [[nodiscard]] server_status append_native_pattern(std::span<const link_record>, identity_ref,
        std::uint32_t&, std::size_t&) noexcept;
    void report_native_links() const noexcept;

    [[nodiscard]] std::span<const object_initialization_record>
    initialization_entries() const noexcept {
        return object_initializations;
    }

    [[nodiscard]] std::span<const derived_type_record>
    derived_type_entries() const noexcept {
        return derived_types;
    }

    [[nodiscard]] std::span<const endpoint_path_record>
    endpoint_path_entries() const noexcept {
        return endpoint_paths;
    }

    [[nodiscard]] std::span<const endpoint_path_step>
    endpoint_path_step_entries() const noexcept {
        return endpoint_path_step_values;
    }

private:
    enum class location_kind : std::uint8_t {
        none = 0,
        type = 1,
        object = 2,
    };

    struct derived_index_slot final {
        std::uint32_t fingerprint = 0;
        type_ref type{};
    };

    struct endpoint_path_index_slot final {
        std::uint32_t fingerprint = 0;
        endpoint_path_handle path{};
    };

    struct member_name_index_slot final {
        type_handle type{};
        string_id name{};
        member_index member{};
    };

    static_assert(sizeof(member_name_index_slot) == 12);

    struct link_target_index_slot final {
        std::uint64_t key = 0;
        link_handle link{};
    };

    struct initialization_target_index_slot final {
        std::uint64_t key = 0;
        std::uint32_t position = 0;
        std::uint32_t reserved = 0;
    };

    static_assert(sizeof(derived_index_slot) == 8);
    static_assert(sizeof(initialization_target_index_slot) == 16);
    static_assert(sizeof(endpoint_path_index_slot) == 8);

    [[nodiscard]] static std::uint32_t encode_location(
        location_kind kind,
        std::uint32_t slot) noexcept;

    [[nodiscard]] static location_kind decode_location_kind(
        std::uint32_t value) noexcept;

    [[nodiscard]] static std::uint32_t decode_location_slot(
        std::uint32_t value) noexcept;

    [[nodiscard]] server_status ensure_identity_slot(
        identity_ref identity) noexcept;

    [[nodiscard]] static std::uint64_t hash_member_name(
        type_handle type,
        string_id name) noexcept;

    [[nodiscard]] server_status ensure_member_name_index_capacity(
        std::size_t additional) noexcept;

    void insert_member_name_index(
        std::vector<member_name_index_slot>& target,
        type_handle type,
        string_id name,
        member_index member) const noexcept;

    [[nodiscard]] member_index find_indexed_member(
        type_handle type,
        string_id name) const noexcept;

    [[nodiscard]] static std::uint64_t hash_derived(
        type_ref child,
        derived_type_kind kind,
        std::uint64_t payload) noexcept;

    [[nodiscard]] static std::uint32_t fingerprint(
        std::uint64_t hash) noexcept;

    [[nodiscard]] type_ref find_derived(
        type_ref child,
        derived_type_kind kind,
        std::uint64_t payload,
        std::uint64_t hash,
        std::uint32_t fingerprint) const noexcept;

    [[nodiscard]] server_status ensure_derived_index_capacity(
        std::size_t additional) noexcept;

    void insert_derived_index(
        std::vector<derived_index_slot>& target,
        type_ref type,
        std::uint64_t hash,
        std::uint32_t fingerprint) const noexcept;


    [[nodiscard]] static std::uint64_t hash_endpoint_path(
        type_ref root_type,
        std::span<const endpoint_path_step> steps) noexcept;

    [[nodiscard]] bool resolve_endpoint_path(
        type_ref root_type,
        std::span<const endpoint_path_step> steps,
        type_ref& output) const noexcept;

    [[nodiscard]] endpoint_path_handle find_endpoint_path(
        type_ref root_type,
        std::span<const endpoint_path_step> steps,
        std::uint64_t hash,
        std::uint32_t fingerprint) const noexcept;

    [[nodiscard]] server_status ensure_endpoint_path_index_capacity(
        std::size_t additional) noexcept;

    void insert_endpoint_path_index(
        std::vector<endpoint_path_index_slot>& target,
        endpoint_path_handle path,
        std::uint64_t hash,
        std::uint32_t fingerprint) const noexcept;

    [[nodiscard]] static std::uint64_t link_target_key(
        object_endpoint target) noexcept;

    [[nodiscard]] server_status ensure_link_target_index_capacity(
        std::size_t additional) noexcept;

    void insert_link_target_index(
        std::vector<link_target_index_slot>& target,
        std::uint64_t key,
        link_handle link) const noexcept;

    [[nodiscard]] link_handle find_link_target(
        object_endpoint target) const noexcept;

    [[nodiscard]] server_status ensure_initialization_target_index_capacity(
        std::size_t additional) noexcept;

    void insert_initialization_target_index(
        std::vector<initialization_target_index_slot>& target,
        std::uint64_t key,
        std::uint32_t position) const noexcept;

    [[nodiscard]] std::uint32_t find_initialization_position(
        object_endpoint target) const noexcept;

    [[nodiscard]] bool reference_binding_compatible(
        type_ref target,
        type_ref source) const noexcept;

    [[nodiscard]] bool scalar_initialization_target(
        type_ref type) const noexcept;

    [[nodiscard]] server_status upsert_initialization(
        object_endpoint target, construction_value value,
        bool& replaced, bool capacity_prepared) noexcept;

    [[nodiscard]] bool endpoint_type(
        object_endpoint endpoint,
        type_ref& output) const noexcept;

    std::vector<std::uint32_t> identity_locations;

    std::vector<type_entry> types;
    std::vector<identity_ref> type_identities;
    std::vector<type_handle> enum_handles;
    std::vector<base_record> base_records;
    std::vector<member_record> member_records;
    std::vector<construction_value> member_construction;

    // Construction-only O(1) lookup accelerator over member_records.
    std::vector<member_name_index_slot> member_name_index;
    std::size_t member_name_index_count = 0;

    std::vector<object_entry> objects;
    std::vector<identity_ref> object_identities;
    std::vector<construction_value> object_construction;

    std::vector<endpoint_path_record> endpoint_paths;
    std::vector<endpoint_path_step> endpoint_path_step_values;
    std::vector<endpoint_path_index_slot> endpoint_path_index;
#ifdef CW_PATH_INTERN_02
    // Standalone experiment only; not persisted or present in production G.
    std::vector<std::uint64_t> endpoint_path_hashes;
#endif

    native_links01::store<link_record> links;
    std::vector<object_initialization_record>
        object_initializations;

    // Transient lookup used only while constructing canonical final G.
    std::vector<initialization_target_index_slot>
        initialization_target_index;
    std::size_t initialization_target_index_count = 0;

    // Transient canonical lookup over the dense link array; not semantic payload.
    std::vector<link_target_index_slot> link_target_index;
    std::size_t link_target_index_count = 0;
    bool publish_index_elide = false;
    bool publish_index_sealed = false;
    void require_publish_link_index_open() const noexcept;

    std::vector<derived_type_record> derived_types;
    std::vector<derived_index_slot> derived_index;
};

}
