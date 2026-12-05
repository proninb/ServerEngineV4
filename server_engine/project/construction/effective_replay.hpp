#pragma once
// PUBLISH-local exact override replay. No Graph ownership or persisted state.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace cw::server::effective_replay01 {
// Normal PUBLISH uses the qualified replay policy. The explicit Source
// profiling build retains its existing scalar instrumentation semantics.
inline constexpr bool enabled() noexcept {
#ifdef CW_PUBLISH_SOURCE_PROFILE
    return false;
#else
    return true;
#endif
}

struct key final {
    std::uint32_t type = 0;
    std::vector<std::uint32_t> targets;
    bool operator==(const key&) const = default;
};
struct key_hash final {
    std::size_t operator()(const key& k) const noexcept {
        std::uint64_t h = 14695981039346656037ull;
        const auto mix = [&h](std::uint32_t v) { h ^= v; h *= 1099511628211ull; };
        mix(k.type); for (auto v : k.targets) mix(v);
        return static_cast<std::size_t>(h);
    }
};
// A cached record has empty target WHO and either empty (relative) or fixed
// source WHO. Exact endpoint values and file_id are retained as native types.
template<class Link, class File, class Hash = key_hash>
class cache final {
public:
    struct pattern final {
        std::vector<Link> links;
        std::vector<File> files;
        mutable std::uint32_t native_id = UINT32_MAX;
        mutable std::uint32_t native_provenance_id = UINT32_MAX;
    };
private:
    // These two counts enforce cache limits; they are not diagnostic counters.
    std::size_t stored_links=0, stored_seeds=0;
    static constexpr std::size_t max_patterns = 65536;
    static constexpr std::size_t max_records = 1048576;
    static constexpr std::size_t max_seed_values = 1048576;
    static constexpr std::size_t max_signature = 4096;
    static constexpr std::size_t max_pattern = 65536;
    std::unordered_map<key, pattern, Hash> patterns;
    key scratch;
    pattern captured;
    bool capturing = false;
public:
    [[nodiscard]] const pattern* select(std::uint32_t type, std::span<const std::uint32_t> seeds) {
        cancel();
        if (seeds.size() > max_signature) { return nullptr; }
        scratch.type=type;
        scratch.targets.assign(seeds.begin(), seeds.end());
        std::sort(scratch.targets.begin(),scratch.targets.end());
        scratch.targets.erase(std::unique(scratch.targets.begin(),scratch.targets.end()),scratch.targets.end());
        const auto found=patterns.find(scratch);
        if (found!=patterns.end()) return &found->second;
        if (patterns.size()>=max_patterns || scratch.targets.size()>max_seed_values-stored_seeds || stored_links>=max_records) {
            return nullptr;
        }
        capturing=true;
        return nullptr;
    }
    // Capture only recipes emitted by the original checked/known path.
    void capture(Link normalized, File file) {
        if (!capturing) return;
        if (captured.links.size()>=max_pattern || captured.links.size()>=max_records-stored_links) {
            cancel(); return;
        }
        captured.links.push_back(normalized); captured.files.push_back(file);
    }
    // Caller MUST have completed all validation and both Graph and SourceMap
    // appends before committing. A failed operation never publishes a pattern.
    void commit() {
        if (!capturing) return;
        capturing=false;
        const auto n=captured.links.size(), s=scratch.targets.size();
        auto [it, inserted]=patterns.emplace(scratch, std::move(captured));
        captured=pattern{};
        if (inserted) { stored_links+=n; stored_seeds+=s; }
    }
    void cancel() noexcept { capturing=false; captured.links.clear(); captured.files.clear(); }
    [[nodiscard]] bool active() const noexcept { return capturing; }
    [[nodiscard]] std::size_t capacity_bytes() const noexcept {
        std::size_t n=patterns.bucket_count()*sizeof(void*) + scratch.targets.capacity()*sizeof(std::uint32_t)
            + captured.links.capacity()*sizeof(Link)+captured.files.capacity()*sizeof(File);
        for (const auto& [k,p]:patterns) n+=sizeof(k)+sizeof(p)+k.targets.capacity()*sizeof(std::uint32_t)
            +p.links.capacity()*sizeof(Link)+p.files.capacity()*sizeof(File);
        return n;
    }
};

template<class Link,class File,class Who>
void expand(std::span<const Link> links, std::span<const File> files, Who who,
            Link* output, File* producers) noexcept {
    for (std::size_t i=0;i<links.size();++i) {
        auto value=links[i];
        if (!value.source.object) value.source.object=who;
        value.target.object=who;
        output[i]=value;
    }
    std::copy(files.begin(),files.end(),producers);
}
}
