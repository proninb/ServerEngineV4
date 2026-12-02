#include "../publish_production_options.hpp"
#pragma once
// Experimental PUBLISH-only ordered replay; never changes persisted IDs.
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
namespace cw::server::source_replay_batch01 {
inline unsigned read_digit(const char* name) noexcept {
#ifdef _MSC_VER
    char* value=nullptr; std::size_t length=0;
    if (::cw::server::production_publish::dupenv_option(&value,&length,name)!=0) { std::free(value); return 0; }
    const auto result=value && length==2 && value[0]>='0' && value[0]<='2' ? unsigned(value[0]-'0') : 0;
    std::free(value); return result;
#else
    const auto* value=::cw::server::production_publish::option(name);
    return value && value[0]>='0' && value[0]<='2' && value[1]=='\0' ? unsigned(value[0]-'0') : 0;
#endif
}
inline unsigned mode() noexcept { static const auto value=read_digit("CW_SOURCE_REPLAY_BATCH");return value; }
inline bool trace() noexcept { static const bool value=read_digit("CW_SOURCE_REPLAY_TRACE")==1;return value; }
struct phase final {
    using clock=std::chrono::steady_clock;
    const char* name; bool active; clock::time_point started{};
    explicit phase(const char* n) noexcept:name(n),active(trace()) {if(active) started=clock::now();}
    phase(const phase&)=delete; phase& operator=(const phase&)=delete;
    void finish() noexcept {if(!active)return;active=false;auto ns=std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now()-started).count();std::fprintf(stderr,"CW_SOURCE_REPLAY_PHASE %s ns=%llu\n",name,static_cast<unsigned long long>(ns));}
    ~phase(){finish();}
};
// One proof per cached plan. Exact raw endpoint values (including direct 0).
// A skipped referent remains invalid until the original checked append succeeds.
template<class Range,class Entries>
bool ready(Range& plan,Entries entries,std::vector<std::uint32_t>& scratch) {
    if(!plan.replay_checked){
        scratch.clear();scratch.reserve(entries.size());
        for(const auto& op:entries) scratch.push_back(op.target.value());
        std::sort(scratch.begin(),scratch.end());
        plan.replay_unique=std::adjacent_find(scratch.begin(),scratch.end())==scratch.end();
        plan.replay_checked=true;
    }
    if(!plan.replay_unique)return false;
    if(!plan.replay_ready)plan.replay_ready=std::all_of(entries.begin(),entries.end(),[](const auto& op){return static_cast<bool>(op.referent);});
    return plan.replay_ready;
}
struct counters final {
    std::uint64_t known=0, whole=0, whole_objects=0;
    void report(unsigned selected,std::size_t defaults) const noexcept {
        if(!trace())return;
        std::fprintf(stderr,"CW_SOURCE_REPLAY_BATCH mode=%u defaults=%llu known=%llu whole=%llu whole_objects=%llu\n",selected,static_cast<unsigned long long>(defaults),static_cast<unsigned long long>(known),static_cast<unsigned long long>(whole),static_cast<unsigned long long>(whole_objects));
    }
};
}
