// Experimental, constructor-local, successful prefix only. No Graph ownership.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
namespace cw::server::detail {
template<class Step, class Type>
struct header_ctor_prefix_cache final {
    static constexpr std::size_t limit = 8;
    std::array<Step, limit> steps{};
    std::size_t count = 0;
    std::uint32_t root = 0;
    Type type{};
    std::string spelling;
    bool ready = false;
    static bool eligible(std::span<const Step> path) noexcept {
        return path.size() >= 2 && path.size() <= limit + 1 && !path.back().name;
    }
    bool matches(std::uint32_t id, std::span<const Step> path) const noexcept {
        if (!ready || !eligible(path) || root != id || count != path.size() - 1) return false;
        for (std::size_t i = 0; i < count; ++i)
            if (steps[i].name != path[i].name || steps[i].index != path[i].index) return false;
        return true;
    }
    void remember(std::uint32_t id, std::span<const Step> path, Type resolved,
                  std::string_view prefix) noexcept {
        if (!eligible(path)) return;
        ready = false;
        try {
            spelling.assign(prefix);
            count = path.size() - 1;
            for (std::size_t i = 0; i < count; ++i) steps[i] = path[i];
            root = id; type = resolved; ready = true;
        } catch (...) { ready = false; } // optional cache allocation failure
    }
};
}
