#pragma once
#include <cstddef>
#include <cstdint>
namespace cw::server::release_link_eligibility01 {
// Preflight only: never retry an actual parallel builder error. A failed
// eligibility predicate is not an invalid semantic project.
enum reason : unsigned { too_few_links=1u, inactive_links=2u, not_compact=4u,
                         census=8u, too_few_lanes=16u };
constexpr unsigned rejection(std::size_t workers, std::size_t links,
    std::size_t live, bool packable, bool census_requested, std::size_t lanes) noexcept {
    return (links<workers?unsigned(too_few_links):0u) |
        (live!=links?unsigned(inactive_links):0u) |
        (!packable?unsigned(not_compact):0u) |
        (census_requested?unsigned(census):0u) |
        (lanes<workers?unsigned(too_few_lanes):0u);
}
}
