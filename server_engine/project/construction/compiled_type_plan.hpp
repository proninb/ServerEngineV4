#pragma once
// PUBLISH-local ordered recipes. Captured from actual DFS, never speculative.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <unordered_map>
#include <vector>

namespace cw::server::compiled_type_plan {
template<class Binding, class Endpoint, class Step,
         std::size_t TypeLimit = 65536, std::size_t EntryLimit = 1048576,
         std::size_t StepLimit = 4194304, std::size_t MapLimit = 16384>
class cache final {
public:
    struct entry final {
        const Binding* binding;
        Endpoint target, referent;
        std::uint32_t prefix_begin, prefix_count;
    };
    struct range final {
        std::size_t begin = 0, count = 0;
        bool ready = false;
        bool replay_checked = false, replay_unique = false, replay_ready = false;
    };
private:
    static_assert(EntryLimit <= UINT32_MAX && StepLimit <= UINT32_MAX);
    std::unordered_map<std::uint32_t, range> types;
    std::vector<entry> ops;
    std::vector<Step> prefixes;
    range* capturing = nullptr;
    std::size_t prefix_start = 0;

    template<class T>
    static void reserve(std::vector<T>& v, std::size_t required, std::size_t limit) {
        if (required > v.capacity()) {
            const auto grown = (std::max)(std::size_t{8}, v.capacity()*2);
            v.reserve((std::min)(limit, (std::max)(required, grown)));
        }
    }
    void discard() noexcept {
        if (!capturing) return;
        ops.resize(capturing->begin);
        prefixes.resize(prefix_start);
        capturing = nullptr; // entry stays not-ready; subsequent objects walk DFS
    }
public:
    [[nodiscard]] range* find(std::uint32_t type) noexcept {
        const auto it = types.find(type);
        return it == types.end() ? nullptr : &it->second;
    }
    // At most one active capture; the graph traversal never inserts another root type.
    [[nodiscard]] bool start(std::uint32_t type) noexcept {
        if (capturing || types.size() >= MapLimit || ops.size() >= EntryLimit) return false;
        try {
            auto [it, inserted] = types.try_emplace(type, range{ops.size(), 0, false});
            if (!inserted) return false;
            capturing = &it->second;
            prefix_start = prefixes.size();
            return true;
        } catch (...) { return false; }
    }
    void record(const Binding& binding, Endpoint target, Endpoint referent,
                std::span<const Step> prefix) noexcept {
        if (!capturing) return;
        if (ops.size()-capturing->begin >= TypeLimit || ops.size() >= EntryLimit ||
            prefix.size() > StepLimit-prefixes.size()) { discard(); return; }
        try {
            reserve(ops, ops.size()+1, EntryLimit);
            reserve(prefixes, prefixes.size()+prefix.size(), StepLimit);
            const auto begin = static_cast<std::uint32_t>(prefixes.size());
            if (!prefix.empty()) prefixes.insert(prefixes.end(), prefix.begin(), prefix.end());
            ops.push_back({&binding, target, referent, begin, static_cast<std::uint32_t>(prefix.size())});
        } catch (...) { discard(); }
    }
    [[nodiscard]] bool finish() noexcept {
        if (!capturing) return false;
        capturing->count = ops.size()-capturing->begin;
        capturing->ready = true;
        capturing = nullptr;
        return true;
    }
    [[nodiscard]] std::span<entry> entries(const range& r) noexcept {
        return std::span<entry>{ops}.subspan(r.begin, r.count);
    }
    [[nodiscard]] std::span<const Step> prefix(const entry& e) const noexcept {
        return std::span<const Step>{prefixes}.subspan(e.prefix_begin,e.prefix_count);
    }
    [[nodiscard]] std::size_t stored() const noexcept { return ops.size(); }
    [[nodiscard]] std::size_t steps() const noexcept { return prefixes.size(); }
    // Vector payload capacity only, excludes unordered_map nodes/buckets.
    [[nodiscard]] std::size_t bytes() const noexcept {
        return ops.capacity()*sizeof(entry)+prefixes.capacity()*sizeof(Step);
    }
};
}
