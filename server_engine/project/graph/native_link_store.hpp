#pragma once
// PUBLISH construction only. Stable logical slots; dense prefix/fallback and
// immutable shared patterns. Legacy contiguous access deliberately fails closed.
#include <algorithm>
#include <cstdint>
#include <cstddef>
#include <cstdlib>
#include <cstdio>
#include <limits>
#include <span>
#include <stdexcept>
#include <vector>
#include <chrono>
namespace cw::server::native_links01 {
[[noreturn]] inline void violation() noexcept { std::fputs("NATIVE_LINK_STORAGE_LEGACY_ACCESS\n",stderr); std::abort(); }
template<class Link> class store final {
    using Who=decltype(Link{}.source.object);
    using Endpoint=decltype(Link{}.source.member);
    struct recipe { Who fixed; Endpoint source,target; };
    struct range { std::uint32_t first,count,base; Who who; }; // zero WHO = dense
    static_assert(sizeof(recipe)==12 && sizeof(range)==16);
    std::vector<Link> dense;
    std::vector<recipe> recipes;
    std::vector<range> runs;
    std::vector<std::uint32_t> directory;
    std::size_t logical=0, prefix=0;
    bool active=false;
    static constexpr std::size_t block=256;
    static std::uint32_t narrow(std::size_t n) {if(n>UINT32_MAX)throw std::length_error("native link range");return static_cast<std::uint32_t>(n);}
    std::size_t locate(std::size_t i) const noexcept {
        if(i>=logical) violation();
        if(!directory.empty()) {auto r=std::size_t(directory[i/block]);while(i>=std::size_t(runs[r].first)+runs[r].count)++r;return r;}
        auto it=std::upper_bound(runs.begin(),runs.end(),i,[](std::size_t n,const range& r){return n<r.first;});
        if(it==runs.begin())violation();
        return std::size_t(it-runs.begin()-1);
    }
    Link decode(const range& r,std::size_t i) const noexcept {
        auto n=std::size_t(r.base)+i-r.first;
        if(!r.who)return dense[n];
        const auto& p=recipes[n];return {{p.fixed?p.fixed:r.who,p.source},{r.who,p.target}};
    }
public:
    bool native() const noexcept{return active;}
    std::size_t size() const noexcept{return active?logical:dense.size();}
    bool empty() const noexcept{return size()==0;}
    void begin() {
        if(active)throw std::logic_error("native begin twice");
        prefix=logical=dense.size();
        if(prefix)runs.push_back({0,narrow(prefix),0,{}});
        active=true;
    }
    void reserve(std::size_t n){if(!active)dense.reserve(n);}
    void append(std::span<const Link> data) {
        if(!active){dense.insert(dense.end(),data.begin(),data.end());return;}
        if(data.empty())return;
        narrow(logical+data.size());narrow(dense.size()+data.size());
        const auto base=narrow(dense.size());
        bool coalesce=!runs.empty()&&!runs.back().who;
        if(!coalesce)runs.push_back({narrow(logical),0,base,{}});
        try {dense.insert(dense.end(),data.begin(),data.end());}catch(...){if(!coalesce)runs.pop_back();throw;}
        runs.back().count+=narrow(data.size());logical+=data.size();directory.clear();
    }
    void push_back(Link value){if(!active){dense.push_back(value);return;}append(std::span<const Link>{&value,1});}
    // id belongs exclusively to one immutable parser cache entry and this store.
    // UINT32_MAX = unpublished; zero is a valid recipe offset.
    void append_pattern(std::span<const Link> normalized,Who who,std::uint32_t& id) {
        if(!active||!who||normalized.empty())throw std::logic_error("native pattern state");
        narrow(logical+normalized.size());
        if(id==UINT32_MAX){
            narrow(recipes.size()+normalized.size());const auto base=narrow(recipes.size());
            for(const auto& v:normalized)if(v.target.object||!v.source.member||!v.target.member)throw std::logic_error("invalid pattern recipe");
            // reserve growth geometrically; no per-pattern exact-capacity reallocations
            const auto needed=recipes.size()+normalized.size();
            if(needed>recipes.capacity())recipes.reserve((std::max)(needed,recipes.capacity()*2));
            for(const auto& v:normalized)recipes.push_back({v.source.object,v.source.member,v.target.member});
            id=base;
        }
        if(std::size_t(id)+normalized.size()>recipes.size())throw std::logic_error("native pattern id");
        runs.push_back({narrow(logical),narrow(normalized.size()),id,who});logical+=normalized.size();directory.clear();
    }
    void seal(){if(!active||!logical)return;directory.resize((logical+block-1)/block);std::size_t r=0;for(std::size_t i=0;i<directory.size();++i){while(i*block>=std::size_t(runs[r].first)+runs[r].count)++r;directory[i]=narrow(r);}}
    void resize(std::size_t n){
        if(!active){dense.resize(n);return;}
        // Native batch rollback is exclusively to the original explicit prefix.
        if(n!=prefix)violation();
        dense.resize(n);runs.clear();recipes.clear();directory.clear();logical=0;prefix=0;active=false;
    }
    Link at(std::size_t i) const noexcept {if(!active)return dense[i];return decode(runs[locate(i)],i);}
    const Link* pointer_at(std::size_t i) const noexcept {if(!active)return &dense[i];auto& r=runs[locate(i)];if(r.who)violation();return &dense[std::size_t(r.base)+i-r.first];}
    Link& mutable_at(std::size_t i) noexcept {if(active)violation();return dense[i];}
    std::span<const Link> dense_entries() const noexcept {if(active)violation();return dense;}
    struct view {
        const store* owner;
        std::size_t size() const noexcept{return owner->size();}
        // Direct read of target columns. Dense callback receives logical offset
        // and records; structural callback receives WHO and immutable recipes.
        template<class Dense,class Structural>
        bool visit_target_runs(Dense&& d,Structural&& p) const {
            const auto& g=*owner;
            if(!g.active)return g.dense.empty()||d(0,std::span<const Link>{g.dense});
            for(const auto& r:g.runs){
                if(r.who){if(!p(r.first,r.who,std::span<const recipe>{g.recipes}.subspan(r.base,r.count)))return false;}
                else if(!d(r.first,std::span<const Link>{g.dense}.subspan(r.base,r.count)))return false;
            }
            return true;
        }
        Link operator[](std::size_t i) const noexcept{return owner->at(i);}
        struct iterator {
            const store* owner;std::size_t i,r;
            Link operator*()const noexcept{return owner->active?owner->decode(owner->runs[r],i):owner->dense[i];}
            iterator& operator++() noexcept{++i;if(owner->active&&r<owner->runs.size()&&i==std::size_t(owner->runs[r].first)+owner->runs[r].count)++r;return *this;}
            bool operator!=(const iterator& other)const noexcept{return i!=other.i;}
        };
        iterator begin()const noexcept{return {owner,0,0};} iterator end()const noexcept{return {owner,size(),0};}
    };
    view entries()const noexcept{return {this};}
    std::size_t dense_count()const noexcept{return dense.size();}
    std::size_t recipe_count()const noexcept{return recipes.size();}
    std::size_t run_count()const noexcept{return runs.size();}
    std::size_t capacity_bytes()const noexcept{return dense.capacity()*sizeof(Link)+recipes.capacity()*sizeof(recipe)+runs.capacity()*sizeof(range)+directory.capacity()*sizeof(std::uint32_t);}
};
}
