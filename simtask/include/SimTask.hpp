#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

/* User-defined entry points. SimTask.lib owns main() and the control protocol. */
inline constexpr int TASK_OK = 0;
inline constexpr int TASK_FAIL = 1;

namespace SimTask {
    void* SharedMemory() noexcept;
    std::size_t SharedMemorySize() noexcept;

    // A bit has a scalar address and an index. Its lifetime is the SHM attachment.
    struct Variable final {
        void* address = nullptr;
        std::uint8_t size = 0;
        std::uint8_t bit = 0xff;

        explicit operator bool() const noexcept { return address != nullptr; }
        bool is_bit() const noexcept {
            return address && bit != 0xff && bit / 8 < size;
        }
        bool read_bit(bool& value) const noexcept {
            if (!is_bit()) return false;
            auto& byte = static_cast<std::uint8_t*>(address)[bit / 8];
            value = (std::atomic_ref{byte}.load(std::memory_order_relaxed) & (1u << (bit % 8))) != 0;
            return true;
        }
        bool write_bit(bool value) const noexcept {
            if (!is_bit()) return false;
            auto& byte = static_cast<std::uint8_t*>(address)[bit / 8];
            const auto mask = static_cast<std::uint8_t>(1u << (bit % 8));
            std::atomic_ref cell{byte};
            if (value) cell.fetch_or(mask, std::memory_order_relaxed);
            else cell.fetch_and(static_cast<std::uint8_t>(~mask), std::memory_order_relaxed);
            return true;
        }
    };

    struct BlockInstance {
        void* address;
        void* order;
        std::uint64_t type_id;
    };

    constexpr std::uint64_t block_type_id(std::string_view key) noexcept {
        std::uint64_t hash = 14695981039346656037ull;
        for (unsigned char byte : key) hash = (hash ^ byte) * 1099511628211ull;
        return hash;
    }

    std::size_t block_count() noexcept;
    bool visit_blocks(bool (*visitor)(BlockInstance, void*), void* context);

    Variable getvar(std::string_view name) noexcept;
    void* object_address(std::string_view name) noexcept;
    std::span<void* const> getvars(std::string_view type, std::string_view base_type = {}) noexcept;
}

void TASKINIT();
int TASKMAIN();
void TASKDONE();
