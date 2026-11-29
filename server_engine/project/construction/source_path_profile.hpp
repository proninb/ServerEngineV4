#pragma once
// Benchmark-only shadow audit; no lookup result is used by the parser.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace cw::server::source_path_profile {
inline bool requested() noexcept {
    const auto* p = std::getenv("CW_SOURCE_PATH_PROFILE");
    return p && p[0] == '1' && p[1] == '\0';
}
inline std::uint64_t budget_from_environment() noexcept {
    if (const auto* p = std::getenv("CW_SOURCE_PATH_PROFILE_BUDGET_MIB")) {
        char* end = nullptr;
        const auto n = std::strtoull(p, &end, 10);
        if (end != p && *end == '\0' && n >= 16 && n <= 1024) return n * 1024ull * 1024ull;
    }
    return 384ull * 1024 * 1024;
}
struct step final {
    std::uint64_t value{};
    std::uint8_t kind{};
    friend bool operator==(const step&, const step&) noexcept = default;
};
using clock = std::chrono::steady_clock;
struct ticket final { bool sampled{}; clock::time_point start{}; };
inline std::uint64_t mix(std::uint64_t h, std::uint64_t v) noexcept {
    return (h ^ v) * 1099511628211ull;
}
inline std::uint64_t hash_steps(std::span<const step> steps) noexcept {
    auto h = mix(14695981039346656037ull, steps.size());
    for (auto s : steps) { h = mix(h, s.kind); h = mix(h, s.value); }
    return h;
}
struct path_view { std::span<const step> steps; std::uint64_t hash; };
struct path_key { std::vector<step> steps; std::uint64_t hash; };
struct path_hash {
    using is_transparent = void;
    std::size_t operator()(const path_key& k) const noexcept { return static_cast<std::size_t>(k.hash); }
    std::size_t operator()(path_view k) const noexcept { return static_cast<std::size_t>(k.hash); }
};
struct path_equal {
    using is_transparent = void;
    std::uint64_t* comparisons{};
    static path_view view(const path_key& k) noexcept { return {k.steps,k.hash}; }
    static path_view view(path_view k) noexcept { return k; }
    template<class A,class B> bool operator()(const A& a, const B& b) const noexcept {
        if (comparisons) ++*comparisons;
        const auto x=view(a), y=view(b);
        return x.hash==y.hash && x.steps.size()==y.steps.size() && std::equal(x.steps.begin(),x.steps.end(),y.steps.begin());
    }
};
struct typed_hash {
    std::size_t operator()(std::uint64_t x) const noexcept {
        x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ull;
        x ^= x >> 27; x *= 0x94d049bb133111ebull;
        return static_cast<std::size_t>(x ^ (x >> 31));
    }
};
struct binding { std::uint32_t value_type{}; std::vector<step> canonical; };
struct counters {
    std::uint64_t requests{}, hits{}, misses{}, conflicts{}, syntax_steps{}, canonical_steps{}, hit_steps{}, member_selectors{}, hit_member_selectors{};
    std::uint64_t samples_hit{}, samples_miss{}, ns_hit{}, ns_miss{};
};
class audit final {
    bool enabled{}, complete=true;
    std::uint64_t budget{}, used{}, tickets{}, comparisons{}, identifier_requests{}, path_lookups{}, typed_lookups{}, skipped{};
    std::uint32_t peak_scratch{};
    std::unordered_set<std::uint32_t> identifiers;
    std::unordered_map<path_key,std::uint32_t,path_hash,path_equal> paths;
    std::unordered_map<std::uint64_t,binding,typed_hash> typed;
    std::array<step,256> scratch{};
    std::size_t length{};
    bool overflow{};
    std::array<counters,2> stats{}; // canonical cursor, direct Source Model
    bool charge(std::uint64_t n) noexcept {
        if (n > budget-used) { complete=false; return false; }
        used += n; return true;
    }
    void append(std::uint8_t kind, std::uint64_t value) noexcept {
        if (!enabled || !complete) return;
        if (length==scratch.size()) { overflow=true; return; }
        scratch[length++]={value,kind};
        peak_scratch=(std::max)(peak_scratch,static_cast<std::uint32_t>(length));
    }
public:
    explicit audit(bool on=false,std::uint64_t limit=budget_from_environment())
        : enabled(on),budget(limit),paths(0,path_hash{},path_equal{&comparisons}) {}
    audit(const audit&)=delete; audit& operator=(const audit&)=delete;
    void identifier(std::uint32_t id) noexcept {
        if (!enabled || !complete || !id) return;
        ++identifier_requests;
        try {
            if (identifiers.find(id)==identifiers.end() && charge(64)) identifiers.insert(id);
        } catch (...) { complete=false; }
    }
    ticket begin() noexcept {
        if (!enabled || !complete) return {};
        length=0; overflow=false;
        // One sample per 1024 attempts, phase varies by block to avoid a fixed
        // period synchronizing with generated PLC statements.
        auto n=tickets++; auto block=n>>10;
        auto offset=typed_hash{}(block)&1023u;
        if ((n&1023u)==offset) return {true,clock::now()};
        return {};
    }
    void member(std::uint32_t id) noexcept { append(1,id); }
    void index(std::int64_t i) noexcept { append(2,static_cast<std::uint64_t>(i)); }
    void dereference() noexcept { append(3,0); }
    template<class Step>
    void observe(ticket t, unsigned route, std::uint32_t root, std::uint32_t value_type,
                 std::span<const Step> canonical) noexcept {
        if (!enabled || !complete) return;
        const auto ns=t.sampled ? static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now()-t.start).count()):0;
        if (overflow || !root || !value_type) { ++skipped; complete=false; return; }
        auto& s=stats[route];
        try {
            const std::span<const step> syntax{scratch.data(),length};
            const path_view v{syntax,hash_steps(syntax)};
            ++path_lookups;
            auto p=paths.find(v);
            std::uint32_t id;
            if (p==paths.end()) {
                if (!charge(128+syntax.size()*sizeof(step))) return;
                id=static_cast<std::uint32_t>(paths.size()+1);
                paths.emplace(path_key{{syntax.begin(),syntax.end()},v.hash},id);
            } else id=p->second;
            const auto key=(std::uint64_t{root}<<32)|id;
            ++typed_lookups;
            auto b=typed.find(key);
            bool hit=false, conflict=false;
            if (b==typed.end()) {
                if (!charge(128+canonical.size()*sizeof(step))) return;
                binding item; item.value_type=value_type; item.canonical.reserve(canonical.size());
                for (const auto& x:canonical) item.canonical.push_back({x.value,static_cast<std::uint8_t>(x.kind)});
                typed.emplace(key,std::move(item));
                ++s.misses;
            } else {
                const auto& old=b->second;
                hit=old.value_type==value_type && old.canonical.size()==canonical.size();
                if (hit) for (std::size_t i=0;i<canonical.size();++i)
                    if (old.canonical[i]!=step{canonical[i].value,static_cast<std::uint8_t>(canonical[i].kind)}) { hit=false; break; }
                if (hit) ++s.hits; else { ++s.conflicts; conflict=true; }
            }
            ++s.requests; s.syntax_steps+=syntax.size(); s.canonical_steps+=canonical.size();
            const auto members=static_cast<std::uint64_t>(std::count_if(syntax.begin(),syntax.end(),[](step x){return x.kind==1;}));
            s.member_selectors+=members;
            if (hit) { s.hit_steps+=syntax.size(); s.hit_member_selectors+=members; }
            if (t.sampled && !conflict) {
                if (hit) { ++s.samples_hit; s.ns_hit+=ns; }
                else { ++s.samples_miss; s.ns_miss+=ns; }
            }
        } catch (...) { complete=false; }
    }
    void print(std::ostream& out) const {
        if (!enabled) return;
        out << "SOURCE_PATH_INTERN_PROFILE complete=" << int(complete)
            << " identifier_requests=" << identifier_requests << " unique_identifiers=" << identifiers.size()
            << " unique_paths=" << paths.size() << " unique_typed_paths=" << typed.size()
            << " endpoint_attempts=" << tickets << " skipped=" << skipped
            << " path_hash_lookups=" << path_lookups << " typed_hash_lookups=" << typed_lookups
            << " path_key_comparisons=" << comparisons << " pool_estimate_bytes=" << used
            << " budget_bytes=" << budget << " peak_scratch=" << peak_scratch;
        for (unsigned i=0;i<2;++i) {
            const auto& s=stats[i]; const auto p=i?" model_":" cursor_";
#define CW_PATH_FIELD(n) out << p << #n << '=' << s.n
            CW_PATH_FIELD(requests); CW_PATH_FIELD(hits); CW_PATH_FIELD(misses); CW_PATH_FIELD(conflicts);
            CW_PATH_FIELD(syntax_steps); CW_PATH_FIELD(canonical_steps); CW_PATH_FIELD(hit_steps);
            CW_PATH_FIELD(member_selectors); CW_PATH_FIELD(hit_member_selectors);
            CW_PATH_FIELD(samples_hit); CW_PATH_FIELD(samples_miss); CW_PATH_FIELD(ns_hit); CW_PATH_FIELD(ns_miss);
#undef CW_PATH_FIELD
        }
        out << '\n';
    }
};
} // namespace cw::server::source_path_profile
