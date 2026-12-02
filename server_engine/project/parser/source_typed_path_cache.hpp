#include "../publish_production_options.hpp"
#pragma once
// Experimental parser-local, positive-only, bounded caches. No Graph mutation.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <span>
#include <vector>
namespace cw::server::typed_path01 {
inline bool flag(const char* name) noexcept {
    const auto* p = ::cw::server::production_publish::option(name); return p && p[0]=='1' && p[1]=='\0';
}
inline std::uint64_t mix(std::uint64_t h, std::uint64_t x) noexcept {
    x ^= x>>30; x *= 0xbf58476d1ce4e5b9ULL; x ^= x>>27;
    x *= 0x94d049bb133111ebULL; x ^= x>>31;
    return (h ^ x)*0x9e3779b97f4a7c15ULL;
}
struct counts { std::uint64_t requests{}, hits{}, misses{}, bypass{}, stores{}; };
// Exact bounded table. No allocations after initialization. Long paths use the legacy route.
template<class Step, class Value, class Key, std::size_t Slots, std::size_t MaxSteps>
class cache final {
    static_assert(Slots && !(Slots & (Slots-1)));
    struct entry { Key key{}; Value value{}; std::array<Step,MaxSteps> steps{}; std::size_t count{}; bool live=false; };
    std::vector<entry> table;
public:
    bool enabled=false, audit=false;
    counts stats{};
    bool start(bool on, bool count) noexcept {
        enabled=on; audit=count;
        if(on) { try {table.resize(Slots);} catch(...) {enabled=false;return false;} }
        return true;
    }
    std::size_t bytes() const noexcept {return table.capacity()*sizeof(entry);}
    bool lookup(Key key, std::uint64_t hash, std::span<const Step> steps, Value& out) noexcept {
        if(!enabled) return false;
        if(audit) ++stats.requests;
        if(steps.size()>MaxSteps) {if(audit) ++stats.bypass;return false;}
        const auto& e=table[hash&(Slots-1)];
        if(e.live && e.key==key && e.count==steps.size() && std::equal(steps.begin(),steps.end(),e.steps.begin())) {
            out=e.value;if(audit) ++stats.hits;return true;
        }
        if(audit) ++stats.misses;
        return false;
    }
    void remember(Key key, std::uint64_t hash, std::span<const Step> steps, const Value& value) noexcept {
        if(!enabled || steps.size()>MaxSteps) return;
        auto& e=table[hash&(Slots-1)]; e.key=key;e.value=value;e.count=steps.size();
        std::copy(steps.begin(),steps.end(),e.steps.begin());e.live=true;if(audit) ++stats.stores;
    }
};
struct path_key {std::uint32_t root{},value{};friend bool operator==(const path_key&,const path_key&) noexcept=default;};
template<class Step> std::uint64_t path_hash(path_key key,std::span<const Step> steps) noexcept {
    auto h=mix(key.root,key.value);h=mix(h,steps.size());for(const auto& s:steps){h=mix(h,s.value);h=mix(h,static_cast<unsigned>(s.kind));}return h;
}
struct index_key {std::uint32_t type{}; std::size_t depth{};friend bool operator==(const index_key&,const index_key&) noexcept=default;};
// Prepared index includes implicit indexed-record member/base/deref steps.
template<class Type,class Array,class Step> struct index_recipe {Type type{};Array array{};std::array<Step,8> delta{};std::size_t count{};};
}
