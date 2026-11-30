#pragma once
#include <cstdint>

namespace cw::server::validated_binding {
// One last-successful recipe per immutable resolved Header binding. The
// binding itself fixes static referent WHO (or relative-to-current-object).
// Compare actual interned endpoint refs, not just local field names/types.
struct key final {
    std::uint32_t root = 0;
    std::uint32_t target = 0;
    std::uint32_t referent = 0;
    friend constexpr bool operator==(const key&, const key&) noexcept = default;
};
struct memo final {
    key previous{};
    bool ready = false;
    [[nodiscard]] bool matches(key current) const noexcept {
        return ready && previous == current;
    }
    void remember(key current) noexcept { previous = current; ready = true; }
};
}
