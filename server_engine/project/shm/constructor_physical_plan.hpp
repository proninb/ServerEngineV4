#pragma once
#include "runtime_plan_profile.hpp"
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string_view>
#include <unordered_set>
#include <vector>
namespace constructor_physical_plan01 {
inline std::uint64_t mix(std::uint64_t x) noexcept {
    x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27; x *= 0x94d049bb133111ebull; return x ^ (x >> 31);
}
struct member_key {
    std::uint32_t record=0; std::string_view field{};
    bool operator==(const member_key&) const noexcept = default;
};
struct member_hash {
    std::size_t operator()(const member_key& k) const noexcept {
        return static_cast<std::size_t>(mix(std::hash<std::string_view>{}(k.field) ^ (std::uint64_t(k.record)*0x9e3779b97f4a7c15ull)));
    }
};
struct path_hash {
    std::size_t operator()(std::uint64_t k) const noexcept { return static_cast<std::size_t>(mix(k)); }
};
inline std::uint64_t path_key(std::uint32_t owner,std::uint32_t path) noexcept {return (std::uint64_t(owner)<<32)|path;}
template<class Key,class Value,class Hash> struct cache {
    struct entry { Key key{}; Value value{}; bool valid=false; };
    std::vector<entry> slots;
    std::unordered_set<Key,Hash> unique;
    bool census;
    std::uint64_t calls=0,hits=0,conflicts=0;
    cache(bool enabled,bool counted,std::size_t count):census(counted) {if(enabled)slots.resize(count);}
    bool probe(const Key& key,Value& result) {
        if(census){++calls;unique.insert(key);}
        if(slots.empty())return false;
        auto& e=slots[Hash{}(key)&(slots.size()-1)];
        if(e.valid && e.key==key){result=e.value;if(census)++hits;return true;}
        if(census && e.valid)++conflicts;
        return false;
    }
    void remember(const Key& key,const Value& value) noexcept {
        if(!slots.empty())slots[Hash{}(key)&(slots.size()-1)]={key,value,true};
    }
    void report(const char* name) const noexcept {
        std::fprintf(stderr,"CW_CTOR_CACHE %s slots=%llu bytes=%llu calls=%llu hits=%llu conflicts=%llu unique=%llu\n",name,
          (unsigned long long)slots.size(),(unsigned long long)(slots.capacity()*sizeof(entry)),(unsigned long long)calls,
          (unsigned long long)hits,(unsigned long long)conflicts,(unsigned long long)unique.size());
    }
};
template<class Member,class Path> struct session {
    const bool single=runtime_plan_profile01::flag("CW_CTOR_SINGLE");
    const bool member_enabled=runtime_plan_profile01::flag("CW_CTOR_MEMBER");
    const bool path_enabled=runtime_plan_profile01::flag("CW_CTOR_PATH");
    const bool census=runtime_plan_profile01::flag("CW_CTOR_CENSUS");
    cache<member_key,Member,member_hash> members{member_enabled,census,65536};
    cache<std::uint64_t,Path,path_hash> paths{path_enabled,census,262144};
    std::uint64_t records=0,semantic_checks=0;
    void record() noexcept {if(census)++records;}
    void semantic() noexcept {if(census)++semantic_checks;}
    ~session() noexcept {
        if (!census) return;
        std::fprintf(stderr,"CW_CTOR_CONFIG single=%d member=%d path=%d census=%d records=%llu semantic=%llu\n",int(single),int(member_enabled),int(path_enabled),int(census),(unsigned long long)records,(unsigned long long)semantic_checks);
        members.report("member");paths.report("path");
    }
};
}
