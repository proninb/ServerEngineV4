#pragma once
// Construction-only compact owner CSR. No full logical Entry projection.
// Recipe spans are borrowed from sealed Native Graph until build returns.
#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>
#include <unordered_map>
#include <chrono>
#include <cstdio>
namespace cw::server::direct_shared_index01 {
using u32=std::uint32_t;using u64=std::uint64_t;
struct run {const void* data; u32 first,count; u32(*read)(const void*,u32);};
inline u64 hash_step(u64 h,u64 v) noexcept{return (h^v)*1099511628211ULL;}
template<class R> u32 read_member(const void* p,u32 i) {
    const auto& m=static_cast<const R*>(p)[i].target;
    if constexpr(requires{m.value();}) { return m.value(); }
    else { return static_cast<u32>(m); }
}
template<class Entry> struct collection {
    std::vector<u32> dense_offsets,range_offsets,offsets;
    std::vector<Entry> dense;
    std::vector<run> ranges;
    template<class Enumerate> bool build(u32 objects,u32 links,Enumerate enumerate) {
        dense_offsets.assign(std::size_t(objects)+1,0);range_offsets=dense_offsets;offsets=dense_offsets;
        u64 next=1;
        auto valid=[&](u32 o,u32 first,u32 n){if(o>=objects||!n||first!=next||next+n>u64(links)+1)return false;next+=n;return true;};
        if(!enumerate([&](u32 o,u32 h,u32){if(!valid(o,h,1))return false;++dense_offsets[o+1];++offsets[o+1];return true;},[&](u32 o,u32 first,auto recipes){if(recipes.empty()||recipes.size()>links||!valid(o,first,static_cast<u32>(recipes.size())))return false;++range_offsets[o+1];offsets[o+1]+=static_cast<u32>(recipes.size());return true;})||next!=u64(links)+1)return false;
        for(u32 o=0;o<objects;++o){dense_offsets[o+1]+=dense_offsets[o];range_offsets[o+1]+=range_offsets[o];offsets[o+1]+=offsets[o];}
        if(offsets.back()!=links)return false;
        auto dc=dense_offsets,rc=range_offsets;dense.resize(dc.back());ranges.resize(rc.back());next=1;
        if(!enumerate([&](u32 o,u32 h,u32 m){if(!valid(o,h,1)||dc[o]>=dense_offsets[o+1])return false;dense[dc[o]++]={m,h};return true;},[&](u32 o,u32 first,auto recipes){if(recipes.empty()||recipes.size()>links||!valid(o,first,static_cast<u32>(recipes.size()))||rc[o]>=range_offsets[o+1])return false;using R=typename decltype(recipes)::value_type; ranges[rc[o]++]={recipes.data(),first,static_cast<u32>(recipes.size()),&read_member<R>};return true;})||next!=u64(links)+1)return false;
        for(u32 o=0;o<objects;++o){if(dc[o]!=dense_offsets[o+1]||rc[o]!=range_offsets[o+1])return false;u64 n=dc[o]-dense_offsets[o];for(u32 i=range_offsets[o];i<rc[o];++i)n+=ranges[i].count;if(n!=offsets[o+1]-offsets[o])return false;}
        return true;
    }
    auto dense_for(u32 o)const{return std::span<const Entry>{dense}.subspan(dense_offsets[o],dense_offsets[o+1]-dense_offsets[o]);}
    auto runs_for(u32 o)const{return std::span<const run>{ranges}.subspan(range_offsets[o],range_offsets[o+1]-range_offsets[o]);}
    std::size_t payload()const{return dense.capacity()*sizeof(Entry)+ranges.capacity()*sizeof(run)+(dense_offsets.capacity()+range_offsets.capacity()+offsets.capacity())*sizeof(u32);}
};
// A cache key describes the immutable recipe span and exact ordered dense keys.
// Sorted member order is independent of interleaving in logical WHERE space;
// duplicate targets are rejected before insertion. Never use pointer identity
// for an unsealed store or across builds. Multi-range owners use checked fallback.
template<class Entry> struct prepared_cache {
    struct record{const void* data;u32 count,type,pattern;u32(*read)(const void*,u32);std::vector<u32> dense_keys,order;};
    std::unordered_map<u64,std::vector<record>> map;
    std::size_t stored=0,patterns=0;
    static constexpr std::size_t max_words=4u*1024u*1024u,max_patterns=16384;
    static u64 hash(u32 type,std::span<const Entry> d,const run& r){u64 h=hash_step(1469598103934665603ULL,type);h=hash_step(h,reinterpret_cast<std::uintptr_t>(r.data));h=hash_step(h,r.count);h=hash_step(h,d.size());for(auto e:d)h=hash_step(h,e.member);return h;}
    const record* find(u32 type,std::span<const Entry> d,const run& r,u64 h)const{auto it=map.find(h);if(it==map.end())return nullptr;for(const auto& q:it->second){if(q.data!=r.data||q.count!=r.count||q.type!=type||q.read!=r.read||q.dense_keys.size()!=d.size())continue;bool same=true;for(std::size_t i=0;i<d.size();++i)if(d[i].member!=q.dense_keys[i]){same=false;break;}if(same)return &q;}return nullptr;}
    void insert(u32 type,std::span<const Entry> d,const run& r,u64 h,u32 pattern,std::span<const Entry> sorted){if(patterns>=max_patterns||d.size()+sorted.size()>max_words-stored)return;record q{r.data,r.count,type,pattern,r.read,{},{}};q.dense_keys.reserve(d.size());q.order.reserve(sorted.size());for(auto e:d)q.dense_keys.push_back(e.member);for(auto e:sorted)q.order.push_back(e.where);stored+=q.dense_keys.size()+q.order.size();map[h].push_back(std::move(q));++patterns;}
    std::size_t payload()const{std::size_t n=0;for(const auto& kv:map){n+=kv.second.capacity()*sizeof(record);for(const auto& q:kv.second)n+=(q.dense_keys.capacity()+q.order.capacity())*sizeof(u32);}return n;}
};
}
