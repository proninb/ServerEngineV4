#pragma once
#include <array>
#include <charconv>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace cw::server::detail {
// Signed relative indices and unsigned scalar indices have distinct spellings.
// Keep the old decimal representation without allocating temporary strings.
template<class Integer>
void append_ctor_index(std::string& text, Integer index) {
    char buf[32];
    const auto result = std::to_chars(buf, buf + sizeof(buf), index);
    text.push_back('[');
    text.append(buf, result.ptr);
    text.push_back(']');
}

// Only spelling is reused. Never cache identity lookup or string interning.
// Parser-local, bounded, exact key check; no negative entries.
template<class Step, std::size_t Slots = 4096, std::size_t Max = 8>
class header_ctor_spelling_cache final {
    static_assert(Slots && (Slots & (Slots-1)) == 0);
    struct entry {
        std::uint32_t root = 0;
        std::size_t count = 0;
        std::array<Step, Max> steps{};
        std::string text;
    };
    std::vector<entry> entries;
public:
    template<class Build>
    const std::string& get(std::uint32_t root, std::span<const Step> steps,
        std::string& scratch, Build build, bool& eligible, bool& hit) {
        eligible = root != 0 && !steps.empty() && steps.size() <= Max;
        hit = false;
        if (!eligible) { build(scratch); return scratch; }
        if (entries.empty()) entries.resize(Slots);
        std::uint64_t hash = root;
        for (const auto& step : steps) {
            hash = (hash ^ step.name.value()) * 1099511628211ull;
            hash = (hash ^ step.index) * 1099511628211ull;
        }
        auto& slot = entries[static_cast<std::size_t>(hash ^ (hash >> 32)) & (Slots-1)];
        if (slot.root == root && slot.count == steps.size()) {
            hit = true;
            for (std::size_t i = 0; i < steps.size(); ++i)
                if (slot.steps[i].name != steps[i].name || slot.steps[i].index != steps[i].index) { hit = false; break; }
            if (hit) return slot.text;
        }
        // Publish only after successful build. Exceptions leave no usable entry.
        slot.root = 0;
        build(slot.text);
        for (std::size_t i = 0; i < steps.size(); ++i) slot.steps[i] = steps[i];
        slot.count = steps.size();
        slot.root = root;
        return slot.text;
    }
};
}
