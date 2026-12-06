#pragma once
// Offset-based exact interner; no view survives a names buffer relocation.
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace cw::server::catalog_preparation {
template<class Slice, class Hash=std::hash<std::string_view>> class name_pool {
    struct slot { std::size_t hash{}; Slice value{}; };
    std::string& names;
    std::vector<slot> table;
    std::size_t used=0;
    Hash hasher{};
    void grow(std::size_t n) {
        std::vector<slot> next(n);
        for(const auto& s:table) if(s.value.size) {
            auto i=s.hash&(n-1); while(next[i].value.size) i=(i+1)&(n-1); next[i]=s;
        }
        table.swap(next);
    }
public:
    explicit name_pool(std::string& storage):names(storage) {}
    void reserve(std::size_t n) {
        std::size_t cap=16;
        while(n>cap/2) {
            if(cap>(std::numeric_limits<std::size_t>::max)()/2) throw std::length_error("name pool capacity");
            cap*=2;
        }
        if(cap>table.size())grow(cap);
    }
    bool store(std::string_view spelling, Slice& value) {
        if(spelling.empty()){value={};return true;}
        if(table.empty())grow(16);
        const auto h=hasher(spelling);
        auto i=h&(table.size()-1);
        while(table[i].value.size){
            const auto& s=table[i];
            if(s.hash==h && std::string_view(names).substr(s.value.offset,s.value.size)==spelling){value=s.value;return true;}
            i=(i+1)&(table.size()-1);
        }
        if(names.size()>UINT32_MAX || spelling.size()>UINT32_MAX-names.size())return false;
        if(used>=table.size()/2){
            if(table.size()>(std::numeric_limits<std::size_t>::max)()/2)throw std::length_error("name pool growth");
            grow(table.size()*2);i=h&(table.size()-1);while(table[i].value.size)i=(i+1)&(table.size()-1);
        }
        value={static_cast<std::uint32_t>(names.size()),static_cast<std::uint32_t>(spelling.size())};
        names.append(spelling);table[i]={h,value};++used;return true;
    }
    std::size_t count() const noexcept{return used;}
    std::size_t capacity_bytes() const noexcept{return table.capacity()*sizeof(slot);}
};

// Stable MSD radix order with terminal symbol 0, byte symbols 1..256.
// Long common prefixes are skipped without copying; equal names retain order.
// Small buckets use the original full-string stable comparison.
template<class Text> void stable_radix(std::vector<std::uint32_t>& order,Text&& text) {
    if(order.size()<2)return;
    struct range {std::size_t begin,end,depth;};
    std::vector<range> pending{{0,order.size(),0}};
    std::vector<std::uint32_t> tmp(order.size());
    auto key=[&](std::uint32_t i,std::size_t depth)->std::size_t {
        const auto s=text(i);return depth<s.size()?1+static_cast<unsigned char>(s[depth]):0;
    };
    while(!pending.empty()) {
        const auto r=pending.back();pending.pop_back();
        if(r.end-r.begin<=1)continue;
        if(r.end-r.begin<=64) {
            std::stable_sort(order.begin()+r.begin,order.begin()+r.end,[&](auto a,auto b){return text(a)<text(b);});continue;
        }
        std::array<std::size_t,257> counts{},starts{},cursor{};
        for(auto i=r.begin;i<r.end;++i)++counts[key(order[i],r.depth)];
        std::size_t used=0,last=0,pos=r.begin;
        for(std::size_t k=0;k<counts.size();++k){starts[k]=pos;pos+=counts[k];if(counts[k]){++used;last=k;}}
        if(used==1){if(last)pending.push_back({r.begin,r.end,r.depth+1});continue;}
        cursor=starts;
        for(auto i=r.begin;i<r.end;++i)tmp[cursor[key(order[i],r.depth)]++]=order[i];
        std::copy(tmp.begin()+r.begin,tmp.begin()+r.end,order.begin()+r.begin);
        for(std::size_t k=1;k<counts.size();++k)if(counts[k]>1)pending.push_back({starts[k],starts[k]+counts[k],r.depth+1});
    }
}
}
