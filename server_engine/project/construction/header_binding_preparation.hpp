#include "../publish_production_options.hpp"
#pragma once
// PUBLISH-local positive-only typed member transitions. Never mutates Graph.
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string_view>
#include <vector>
namespace cw::server::header_binding_preparation01 {
inline unsigned env(const char* name, unsigned fallback) noexcept {
#ifdef _MSC_VER
    char* p=nullptr; std::size_t n=0;
    if (::cw::server::production_publish::dupenv_option(&p,&n,name)!=0) { std::free(p); return fallback; }
    const unsigned v=p && n==2 && p[0]>='0' && p[0]<='9' ? unsigned(p[0]-'0'):fallback;
    std::free(p);return v;
#else
    const auto* p=::cw::server::production_publish::option(name);
    return p && p[0]>='0' && p[0]<='9' && p[1]=='\0' ? unsigned(p[0]-'0'):fallback;
#endif
}
inline unsigned workers() noexcept { static const auto n=env("CW_HEADER_BIND_WORKERS",1);return n; }
inline bool memo_enabled() noexcept { static const bool b=env("CW_HEADER_BIND_MEMO",0)==1;return b; }
struct counts { std::uint64_t calls=0,hits=0,misses=0,stored=0,conflicts=0; };
template<class Type,class Step,std::size_t Slots=8192,std::size_t MaxSteps=8>
class cache final {
    static_assert(Slots && !(Slots&(Slots-1)));
    struct entry { std::string_view field;Type input{},output{};std::size_t depth=0,count=0;bool valid=false;std::array<Step,MaxSteps> steps{}; };
    std::vector<entry> entries;
    std::size_t slot(Type input,std::string_view field,std::size_t depth) const noexcept {
        auto h=static_cast<std::uint64_t>(std::hash<std::string_view>{}(field));
        h^=std::uint64_t(input.value())*0x9e3779b185ebca87ULL;h^=depth*0xc2b2ae3d27d4eb4fULL;
        h^=h>>33;h*=0xff51afd7ed558ccdULL;h^=h>>33;return std::size_t(h)&(Slots-1);
    }
public:
    counts stats;
    explicit cache(bool enabled) { if(enabled) entries.resize(Slots); }
    std::size_t bytes() const noexcept {return entries.capacity()*sizeof(entry);}
    template<class Endpoint,class Resolve,class Success>
    auto member(Endpoint& endpoint,std::string_view field,Resolve&& resolve,Success&& success) {
        ++stats.calls;
        if(entries.empty()) return resolve();
        const auto input=endpoint.type;const auto depth=endpoint.path.size();auto& e=entries[slot(input,field,depth)];
        if(e.valid && e.input==input && e.field==field && e.depth==depth) {
            endpoint.path.insert(endpoint.path.end(),e.steps.begin(),e.steps.begin()+e.count);
            endpoint.type=e.output;++stats.hits;return success();
        }
        ++stats.misses;if(e.valid)++stats.conflicts;
        auto result=resolve();
        if(result==success() && endpoint.path.size()>=depth && endpoint.path.size()-depth<=MaxSteps) {
            e.field=field;e.input=input;e.output=endpoint.type;e.depth=depth;e.count=endpoint.path.size()-depth;
            for(std::size_t i=0;i<e.count;++i)e.steps[i]=endpoint.path[depth+i];
            e.valid=true;++stats.stored;
        }
        return result;
    }
};
inline std::uint64_t now() noexcept {return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();}
struct lane_report {counts stats{};std::size_t bytes=0,done=0;std::uint64_t ns=0;};
inline void report(unsigned n,bool memo,std::size_t bindings,const std::vector<lane_report>& reports,std::uint64_t work,std::uint64_t merge) noexcept {
    counts c{};std::size_t bytes=0,done=0;for(const auto& r:reports){c.calls+=r.stats.calls;c.hits+=r.stats.hits;c.misses+=r.stats.misses;c.stored+=r.stats.stored;c.conflicts+=r.stats.conflicts;bytes+=r.bytes;done+=r.done;}
    std::fprintf(stderr,"CW_HEADER_BIND_PREP workers=%u memo=%u bindings=%llu done=%llu calls=%llu hits=%llu misses=%llu stored=%llu conflicts=%llu cache_bytes=%llu work_ns=%llu merge_ns=%llu\n",n,unsigned(memo),(unsigned long long)bindings,(unsigned long long)done,(unsigned long long)c.calls,(unsigned long long)c.hits,(unsigned long long)c.misses,(unsigned long long)c.stored,(unsigned long long)c.conflicts,(unsigned long long)bytes,(unsigned long long)work,(unsigned long long)merge);
    for(std::size_t i=0;i<reports.size();++i)std::fprintf(stderr,"CW_HEADER_BIND_LANE lane=%llu done=%llu ns=%llu\n",(unsigned long long)i,(unsigned long long)reports[i].done,(unsigned long long)reports[i].ns);
}
}
