#pragma once
// Disk envelope only. The named _vars IPC mapping contains unmodified VAR3.
#include "task_compact_catalog.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace cw::server::task_runtime::catalog_cache {
using digest = std::array<std::byte, 32>;
inline constexpr std::uint64_t disk_magic = 0x3145484341435754ull;
inline constexpr std::uint32_t version = 2; // Bump if producer semantics or key coverage changes.
inline constexpr std::size_t max_payload = 512ull * 1024 * 1024;
struct record {
    std::uint64_t magic = disk_magic;
    std::uint32_t schema = version, reserved = 0;
    std::uint64_t bytes = 0;
    digest key{}, payload_sha{};
};
static_assert(sizeof(record) == 88);

template<class Hash>
std::span<const std::byte> validate(std::span<const std::byte> disk, const digest& key,
    std::span<const std::byte> runtime, Hash&& hash) {
    if (disk.size() < sizeof(record)) return {};
    const auto h = compact::read<record>(disk.data());
    if (h.magic != disk_magic || h.schema != version || h.reserved || h.key != key ||
        !h.bytes || h.bytes > max_payload || h.bytes != disk.size()-sizeof(record)) return {};
    const auto payload = disk.subspan(sizeof(record));
    if (payload.size() < sizeof(variable_catalog_header) ||
        compact::read<variable_catalog_header>(payload.data()).size != payload.size() ||
        hash(payload) != h.payload_sha || !compact::view(payload,runtime).valid()) return {};
    return payload;
}
}
