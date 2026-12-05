#pragma once
// Private deferred SourceMap staging: exact producer order, implicit WHEREs.
#include <algorithm>
#include "provenance_bulk.hpp"
#include <cstdint>
#include <cstddef>
#include <span>
#include <stdexcept>
#include <vector>
#include <utility>
namespace cw::server::native_links01 {
template<class File> class staged_store final {
public:
    struct frequency {File file;std::uint32_t count;};
private:
    struct pattern {std::vector<File> files;std::vector<frequency> counts;};
    struct range {std::uint32_t first,count,base,first_slot;}; // slot=0: dense fallback
    std::vector<pattern> patterns;
    std::vector<range> runs;
    std::size_t logical=0, dense_count=0;
    bool active=false;
    static std::uint32_t narrow(std::size_t n){if(n>UINT32_MAX)throw std::length_error("staged source range");return static_cast<std::uint32_t>(n);}
public:
    bool enabled()const noexcept{return active;}
    std::size_t size()const noexcept{return logical;}
    void begin(){if(active||logical)throw std::logic_error("staged source begin");active=true;}
    void reset() noexcept{*this=staged_store{};}
    void note_dense(std::size_t start,std::size_t count){
        if(!active)return;
        if(start!=dense_count||!count)throw std::logic_error("staged dense continuity");
        narrow(logical+count);narrow(dense_count+count);
        if(!runs.empty()&&!runs.back().first_slot)runs.back().count+=narrow(count);
        else runs.push_back({narrow(logical),narrow(count),narrow(start),0});
        logical+=count;dense_count+=count;
    }
    // id is owned by one immutable effective cache entry, for this one staging map.
    std::span<const frequency> prepare(std::span<const File> files,std::uint32_t& id){
        if(!active||files.empty())throw std::logic_error("staged pattern state");
        if(id==UINT32_MAX){
            pattern p;p.files.assign(files.begin(),files.end());auto sorted=p.files;
            for(auto f:sorted)if(!f)throw std::logic_error("invalid producer");
            std::sort(sorted.begin(),sorted.end(),[](File a,File b){return a.value()<b.value();});
            for(auto f:sorted){if(!p.counts.empty()&&p.counts.back().file==f)++p.counts.back().count;else p.counts.push_back({f,1});}
            const auto next=narrow(patterns.size());if(next==UINT32_MAX)throw std::length_error("staged pattern count");
            patterns.push_back(std::move(p));id=next;
        }
        if(id>=patterns.size()||patterns[id].files.size()!=files.size())throw std::logic_error("staged pattern id");
        return patterns[id].counts;
    }
    void append_pattern(std::uint32_t id,std::size_t first_slot){
        if(!active||!first_slot||id>=patterns.size())throw std::logic_error("staged pattern append");
        auto n=patterns[id].files.size();narrow(logical+n);narrow(first_slot+n-1);
        runs.push_back({narrow(logical),narrow(n),id,narrow(first_slot)});logical+=n;
    }
    template<class Record,class Make>
    void append_range(std::span<const Record> dense,std::size_t first,std::size_t count,std::vector<Record>& out,Make make, std::uint32_t kind_bits)const{
        if(first>logical||count>logical-first||dense.size()!=dense_count)throw std::logic_error("staged range bounds");
        if(!count)return;
        auto it=std::upper_bound(runs.begin(),runs.end(),first,[](std::size_t n,const range& r){return n<r.first;});
        if(it==runs.begin())throw std::logic_error("staged range missing");
        --it;
        while(count){
            auto offset=first-it->first;
            auto n=(std::min)(count,std::size_t(it->count)-offset);
            if(!n)throw std::logic_error("staged zero range");
            if(!it->first_slot){auto base=std::size_t(it->base)+offset;out.insert(out.end(),dense.begin()+base,dense.begin()+base+n);}
            else {auto& p=patterns[it->base];
                append_producer_block(std::span<const File>{p.files}.subspan(offset,n),static_cast<std::uint32_t>(it->first_slot+offset),out,make,kind_bits);
            }
            first+=n;count-=n;++it;
        }
    }
    std::size_t capacity_bytes()const noexcept{std::size_t n=runs.capacity()*sizeof(range)+patterns.capacity()*sizeof(pattern);for(auto& p:patterns)n+=p.files.capacity()*sizeof(File)+p.counts.capacity()*sizeof(frequency);return n;}
    std::size_t pattern_count()const noexcept{return patterns.size();}
};
}
