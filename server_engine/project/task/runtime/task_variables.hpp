#pragma once

#include <cstdint>
#include <string_view>

namespace cw::server::task_runtime {
inline constexpr std::string_view variable_catalog_suffix = "_vars";

struct variable_catalog_header {
    std::uint32_t magic;
    std::uint32_t count;
    std::uint64_t size;
};

inline std::uint64_t task_object_name_hash(std::string_view name) noexcept {
    std::uint64_t hash = 14695981039346656037ull;
    for (unsigned char byte : name) hash = (hash ^ byte) * 1099511628211ull;
    return hash;
}

static_assert(sizeof(variable_catalog_header) == 16);
}
