#pragma once

#include <cstdint>
#include <string_view>

namespace cw::server::task_runtime {
inline constexpr std::uint32_t variable_catalog_magic = 0x31524156;
inline constexpr std::string_view variable_catalog_suffix = "_vars";
inline constexpr std::uint8_t no_bit = 0xff;

struct variable_catalog_header {
    std::uint32_t magic;
    std::uint32_t count;
    std::uint64_t size;
};

struct variable_catalog_entry {
    std::uint64_t offset;
    std::uint32_t name_offset;
    std::uint32_t name_size;
    std::uint8_t size;
    std::uint8_t bit;
    std::uint8_t bit_count;
    std::uint8_t reserved[5];
};

inline constexpr std::uint32_t task_object_catalog_magic = 0x314a424f;

struct task_object_catalog_footer {
    std::uint64_t table_offset;
    std::uint32_t count;
    std::uint32_t magic;
};

struct task_object_catalog_entry {
    std::uint64_t offset;
    std::uint32_t name_offset, name_size;
    std::uint32_t type_offset, type_size;
    std::uint32_t view_offset, view_size;
};

// The index precedes the legacy object table, keeping the legacy footer readable.
inline constexpr std::uint64_t task_object_index_magic = 0x31584449574f4343;

struct task_object_index_header {
    std::uint64_t magic;
    std::uint64_t offset_count;
    std::uint32_t slot_count;
    std::uint32_t group_count;
};

struct task_object_index_group {
    std::uint32_t type_offset, type_size;
    std::uint32_t view_offset, view_size;
    std::uint64_t begin, count;
};

inline std::uint64_t task_object_name_hash(std::string_view name) noexcept {
    std::uint64_t hash = 14695981039346656037ull;
    for (unsigned char byte : name) hash = (hash ^ byte) * 1099511628211ull;
    return hash;
}

static_assert(sizeof(task_object_index_header) == 24);
static_assert(sizeof(task_object_index_group) == 32);
static_assert(sizeof(task_object_catalog_footer) == 16);
static_assert(sizeof(task_object_catalog_entry) == 32);

static_assert(sizeof(variable_catalog_header) == 16);
static_assert(sizeof(variable_catalog_entry) == 24);
}
