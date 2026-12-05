#include "../publish_production_options.hpp"
/* Experimental v33 section 25, little endian, 8-byte directory records.
 * Only dense PUBLISH produces it. No server object lifetime or mmap ownership.
 * All offsets below are u32 word offsets relative to section 25.
 */
#pragma once
#include "direct_shared_index.hpp"
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstdio>
#include <thread>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <unordered_map>
#include <vector>
namespace cw::server::shared_link_index_experiment {
using u32=std::uint32_t; using u64=std::uint64_t;
constexpr u32 magic=0x31494c53u; // SLI1
constexpr u32 no_slot=UINT32_MAX;
constexpr u32 header_words=16;

// Diagnostic switches are fixed for the process lifetime. Default is serial.
inline unsigned validation_option(const char* name) noexcept {
#ifdef _MSC_VER
    char value[8]{}; std::size_t size=0;
    if (::cw::server::production_publish::getenv_option_s(&size,value,sizeof(value),name)!=0 || size!=2) return 0;
    const char c=value[0];
#else
    const char* value=::cw::server::production_publish::option(name);
    if (!value || !value[0] || value[1]) return 0;
    const char c=value[0];
#endif
    return c>='0' && c<='9' ? unsigned(c-'0') : 0;
}
inline unsigned validation_workers() noexcept {
    static const unsigned n=[]() noexcept {
        const auto x=validation_option("CW_VALIDATION_WORKERS");
        const unsigned actual=x==2||x==4||x==8?x:1u;
        if (validation_option("CW_BIND_LIFETIME_PROFILE")==1) {
            std::fprintf(stderr,"CW_VALIDATION_CONFIG\t%u\n",actual);
            std::fflush(stderr);
        }
        return actual;
    }();
    return n;
}
inline bool reuse_enabled() noexcept {static const bool yes=validation_option("CW_VALIDATION_REUSE")==1;return yes;}
inline bool touch_enabled() noexcept {static const bool yes=validation_option("CW_VALIDATION_TOUCH")==1;return yes;}
// Read-only explicit first-touch control, not an OS prefetch guarantee.
inline void touch_pages(std::span<const std::byte> bytes) noexcept {
    const auto* p=reinterpret_cast<const volatile unsigned char*>(bytes.data());
    for (std::size_t at=0;at<bytes.size();at+=4096) (void)p[at];
    if (!bytes.empty()) (void)p[bytes.size()-1];
}
// All workers are joined before returning, including partial thread-start failure.
// No shared mutable validation state, no skipped ranges and no persisted changes.
template<class F> bool validate_ranges(u32 count,F fn) noexcept {
    const unsigned n=std::min<unsigned>(validation_workers(),count);
    if (n<=1) return fn(0,count);
    try {
        std::array<bool,8> ok{};
        {
            std::array<std::jthread,7> threads;
            auto run=[&](unsigned i) noexcept {
                const auto a=static_cast<u32>(u64(count)*i/n);
                const auto b=static_cast<u32>(u64(count)*(i+1)/n);
                ok[i]=fn(a,b);
            };
            for (unsigned i=1;i<n;++i) threads[i-1]=std::jthread(run,i);
            run(0);
        }
        for (unsigned i=0;i<n;++i) if (!ok[i]) return false;
        return true;
    } catch (...) {
        // jthread destructors have joined every started worker; retry all ranges.
        std::fprintf(stderr,"CW_VALIDATION_FALLBACK\n");
        std::fflush(stderr);
        return fn(0,count);
    }
}

inline u64 mix(u64 x) noexcept {x^=x>>30;x*=0xbf58476d1ce4e5b9ULL;x^=x>>27;x*=0x94d049bb133111ebULL;return x^(x>>31);}
inline u32 get(const std::byte* p) noexcept {u32 v;std::memcpy(&v,p,4);return v;}
struct Entry {u32 member,where;};
struct Binding {u32 pattern,begin;};
struct Pattern {u32 begin,count,local_begin,mask;};
static_assert(sizeof(Entry)==8 && sizeof(Binding)==8 && sizeof(Pattern)==16);
// Generic source callbacks return zero-based object WHERE, raw endpoint key,
// raw Type and active state. No historical handles are renumbered.
template<class Owner,class Member,class Type,class Live>
bool build(u32 objects,u32 links,Owner owner,Member member,Type type,Live live,std::vector<u32>& output) {
    output.clear();
    if constexpr(std::endian::native!=std::endian::little) return false;
    if(objects>=0x3fffffffu || links>0x3fffffffu) return false;
    std::vector<u32> offsets(std::size_t(objects)+1),cursor;
    for(u32 h=1;h<=links;++h){auto o=owner(h);if(o>=objects)return false;++offsets[o+1];}
    for(u32 o=0;o<objects;++o) offsets[o+1]+=offsets[o];
    if(offsets.back()!=links)return false;
    cursor=offsets;
    std::vector<Entry> entries(links);
    for(u32 h=1;h<=links;++h){auto o=owner(h);if(o>=objects||cursor[o]>=offsets[o+1])return false;entries[cursor[o]++]={member(h),h};}
    std::vector<Binding> bindings(objects);
    std::vector<Pattern> patterns;
    std::vector<u32> keys,handles(links),types,slots,bitmap((u64(links)+31)/32);
    std::unordered_map<u64,std::vector<u32>> groups;
    for(u32 o=0;o<objects;++o){
        const u32 a=offsets[o],b=offsets[o+1],n=b-a,t=type(o);
        auto first=entries.begin()+a,last=entries.begin()+b;
        std::sort(first,last,[](Entry x,Entry y){return x.member<y.member;});
        if(std::adjacent_find(first,last,[](Entry x,Entry y){return x.member==y.member;})!=last)return false;
        u64 hash=mix(t);for(u32 i=a;i<b;++i)hash=mix(hash^entries[i].member);
        auto& candidates=groups[hash];u32 id=no_slot;
        for(auto p:candidates){const auto& q=patterns[p];if(types[p]!=t||q.count!=n)continue;bool same=true;for(u32 j=0;j<n;++j)if(keys[q.begin+j]!=entries[a+j].member){same=false;break;}if(same){id=p;break;}}
        if(id==no_slot){if(patterns.size()>=no_slot||keys.size()+u64(n)>no_slot)return false;id=static_cast<u32>(patterns.size());patterns.push_back({static_cast<u32>(keys.size()),n,0,0});types.push_back(t);candidates.push_back(id);for(u32 i=a;i<b;++i)keys.push_back(entries[i].member);}
        bindings[o]={id,a};for(u32 i=a;i<b;++i){const auto h=entries[i].where;handles[i]=h;if(live(h))bitmap[(h-1)/32]|=u32(1)<<((h-1)%32);}
    }
    for(auto& p:patterns){if(!p.count)continue;u64 cap=std::bit_ceil(u64(p.count)*2);if(cap>no_slot||slots.size()+cap>no_slot)return false;p.local_begin=static_cast<u32>(slots.size());p.mask=static_cast<u32>(cap-1);slots.resize(slots.size()+static_cast<std::size_t>(cap));for(u32 j=0;j<p.count;++j){u32 pos=static_cast<u32>(mix(keys[p.begin+j]))&p.mask;while(slots[p.local_begin+pos])pos=(pos+1)&p.mask;slots[p.local_begin+pos]=j+1;}}
    const u64 total=header_words+u64(objects)*2+u64(patterns.size())*4+keys.size()+handles.size()+slots.size()+bitmap.size();
    if(total+1>no_slot)return false;
    output.reserve(static_cast<std::size_t>((total+1)&~u64(1)));output.resize(header_words);
    output[0]=magic;output[1]=1;output[2]=objects;output[3]=links;output[4]=static_cast<u32>(patterns.size());output[5]=static_cast<u32>(keys.size());output[6]=static_cast<u32>(slots.size());output[7]=static_cast<u32>(bitmap.size());
    output[8]=static_cast<u32>(output.size());for(auto b:bindings){output.push_back(b.pattern);output.push_back(b.begin);}
    output[9]=static_cast<u32>(output.size());for(auto p:patterns){output.push_back(p.begin);output.push_back(p.count);output.push_back(p.local_begin);output.push_back(p.mask);}
    output[10]=static_cast<u32>(output.size());output.insert(output.end(),keys.begin(),keys.end());
    output[11]=static_cast<u32>(output.size());output.insert(output.end(),handles.begin(),handles.end());
    output[12]=static_cast<u32>(output.size());output.insert(output.end(),slots.begin(),slots.end());
    output[13]=static_cast<u32>(output.size());output.insert(output.end(),bitmap.begin(),bitmap.end());
    output[14]=static_cast<u32>(output.size());if(output.size()%2)output.push_back(0);return true;
}
template<class Enumerate,class Type,class Live>
bool build_direct(u32 objects,u32 links,Enumerate enumerate,Type type,Live live,std::vector<u32>& output) {
    output.clear();
    if constexpr(std::endian::native!=std::endian::little) return false;
    if(objects>=0x3fffffffu || links>0x3fffffffu) return false;
    direct_shared_index01::collection<Entry> data;
    if(!data.build(objects,links,enumerate))return false;
    const auto& offsets=data.offsets;
    direct_shared_index01::prepared_cache<Entry> cache;
    std::vector<Entry> scratch;
    std::vector<Binding> bindings(objects);
    std::vector<Pattern> patterns;
    std::vector<u32> keys,handles(links),types,slots,bitmap((u64(links)+31)/32);
    std::unordered_map<u64,std::vector<u32>> groups;
    for(u32 o=0;o<objects;++o){
        const u32 a=offsets[o],n=offsets[o+1]-a,t=type(o);
        const auto d=data.dense_for(o);const auto rs=data.runs_for(o);
        const bool eligible=rs.size()==1;
        u64 signature=0;
        if(eligible){signature=cache.hash(t,d,rs[0]);
            if(const auto* hit=cache.find(t,d,rs[0],signature)){
                bindings[o]={hit->pattern,a};
                for(u32 j=0;j<n;++j){const u32 p=hit->order[j];const u32 h=p<d.size()?d[p].where:rs[0].first+p-static_cast<u32>(d.size());handles[a+j]=h;if(live(h))bitmap[(h-1)/32]|=u32(1)<<((h-1)%32);}
                continue;
            }
        }
        scratch.clear();
        for(u32 i=0;i<d.size();++i)scratch.push_back({d[i].member,eligible?i:d[i].where});
        for(const auto& r:rs)for(u32 i=0;i<r.count;++i)scratch.push_back({r.read(r.data,i),eligible?static_cast<u32>(d.size())+i:r.first+i});
        if(scratch.size()!=n)return false;
        if(n>1){std::sort(scratch.begin(),scratch.end(),[](Entry x,Entry y){return x.member<y.member;});}
        if(std::adjacent_find(scratch.begin(),scratch.end(),[](Entry x,Entry y){return x.member==y.member;})!=scratch.end())return false;
        u64 hash=mix(t);for(const auto e:scratch)hash=mix(hash^e.member);
        auto& candidates=groups[hash];u32 id=no_slot;
        for(auto p:candidates){const auto& q=patterns[p];if(types[p]!=t||q.count!=n)continue;bool same=true;for(u32 j=0;j<n;++j)if(keys[q.begin+j]!=scratch[j].member){same=false;break;}if(same){id=p;break;}}
        if(id==no_slot){if(patterns.size()>=no_slot||keys.size()+u64(n)>no_slot)return false;id=static_cast<u32>(patterns.size());patterns.push_back({static_cast<u32>(keys.size()),n,0,0});types.push_back(t);candidates.push_back(id);for(auto e:scratch)keys.push_back(e.member);}
        if(eligible)cache.insert(t,d,rs[0],signature,id,scratch);
        bindings[o]={id,a};
        for(u32 j=0;j<n;++j){const u32 p=scratch[j].where;const u32 h=!eligible?p:(p<d.size()?d[p].where:rs[0].first+p-static_cast<u32>(d.size()));handles[a+j]=h;if(live(h))bitmap[(h-1)/32]|=u32(1)<<((h-1)%32);}
    }
    for(auto& p:patterns){if(!p.count)continue;u64 cap=std::bit_ceil(u64(p.count)*2);if(cap>no_slot||slots.size()+cap>no_slot)return false;p.local_begin=static_cast<u32>(slots.size());p.mask=static_cast<u32>(cap-1);slots.resize(slots.size()+static_cast<std::size_t>(cap));for(u32 j=0;j<p.count;++j){u32 pos=static_cast<u32>(mix(keys[p.begin+j]))&p.mask;while(slots[p.local_begin+pos])pos=(pos+1)&p.mask;slots[p.local_begin+pos]=j+1;}}
    const u64 total=header_words+u64(objects)*2+u64(patterns.size())*4+keys.size()+handles.size()+slots.size()+bitmap.size();
    if(total+1>no_slot)return false;
    output.reserve(static_cast<std::size_t>((total+1)&~u64(1)));output.resize(header_words);
    output[0]=magic;output[1]=1;output[2]=objects;output[3]=links;output[4]=static_cast<u32>(patterns.size());output[5]=static_cast<u32>(keys.size());output[6]=static_cast<u32>(slots.size());output[7]=static_cast<u32>(bitmap.size());
    output[8]=static_cast<u32>(output.size());for(auto b:bindings){output.push_back(b.pattern);output.push_back(b.begin);}
    output[9]=static_cast<u32>(output.size());for(auto p:patterns){output.push_back(p.begin);output.push_back(p.count);output.push_back(p.local_begin);output.push_back(p.mask);}
    output[10]=static_cast<u32>(output.size());output.insert(output.end(),keys.begin(),keys.end());
    output[11]=static_cast<u32>(output.size());output.insert(output.end(),handles.begin(),handles.end());
    output[12]=static_cast<u32>(output.size());output.insert(output.end(),slots.begin(),slots.end());
    output[13]=static_cast<u32>(output.size());output.insert(output.end(),bitmap.begin(),bitmap.end());
    output[14]=static_cast<u32>(output.size());if(output.size()%2)output.push_back(0);
    std::fprintf(stderr,"DIRECT_INDEX_STATS mode=4 links=%u objects=%u patterns=%llu keys=%llu dense_entries=%llu range_count=%llu collection_payload=%llu scratch_payload=%llu full_entry_bytes=0 cached_words=%llu cache_patterns=%llu cache_payload=%llu\n",links,objects,(unsigned long long)patterns.size(),(unsigned long long)keys.size(),(unsigned long long)data.dense.size(),(unsigned long long)data.ranges.size(),(unsigned long long)data.payload(),(unsigned long long)(scratch.capacity()*sizeof(Entry)),(unsigned long long)cache.stored,(unsigned long long)cache.patterns,(unsigned long long)cache.payload());
    return true;
}
// Trivially copyable, non-owning view; only bind after outer section bounds checks.
struct View {
    const std::byte* data=nullptr;
    u32 objects=0,links=0,patterns=0,keys=0,slots=0,bitmap=0;
    u32 bo=0,po=0,ko=0,ho=0,so=0,lo=0;
    u32 word(u64 i)const noexcept{return get(data+static_cast<std::size_t>(i)*4);}
    bool bind(std::span<const std::byte> bytes,u64 expected_objects,u64 expected_links,u64 expected_live) noexcept {
        *this={};
        if constexpr(std::endian::native!=std::endian::little)return false;
        if(bytes.size()<header_words*4||bytes.size()%8||bytes.size()/4>no_slot)return false;
        View v;v.data=bytes.data();if(v.word(0)!=magic||v.word(1)!=1||v.word(15))return false;
        v.objects=v.word(2);v.links=v.word(3);v.patterns=v.word(4);v.keys=v.word(5);v.slots=v.word(6);v.bitmap=v.word(7);
        if(v.objects!=expected_objects||v.links!=expected_links||v.links>0x3fffffffu||v.objects>=0x3fffffffu||v.patterns>v.objects||v.keys>v.links||v.bitmap!=(u64(v.links)+31)/32)return false;
        u64 end=header_words;
        auto section=[&](u32 h,u64 n,u32& pos){if(v.word(h)!=end)return false;pos=static_cast<u32>(end);end+=n;return end<=bytes.size()/4;};
        if(!section(8,u64(v.objects)*2,v.bo)||!section(9,u64(v.patterns)*4,v.po)||!section(10,v.keys,v.ko)||!section(11,v.links,v.ho)||!section(12,v.slots,v.so)||!section(13,v.bitmap,v.lo)||v.word(14)!=end||((end+1)&~u64(1))!=bytes.size()/4||(end%2&&v.word(end)))return false;
        // Contiguous, non-overlapping pattern columns and exact canonical local hash shape.
        const auto workers=validation_workers();
        const auto pattern_ok=[&](u32 id) noexcept {
            const u64 p=u64(v.po)+u64(id)*4;
            const u32 a=v.word(p),n=v.word(p+1),s=v.word(p+2),m=v.word(p+3);
            if(!n) return true;
            const u64 cap=u64(m)+1;
            for(u32 j=1;j<n;++j)if(v.word(u64(v.ko)+a+j-1)>=v.word(u64(v.ko)+a+j))return false;
            u64 occupied=0;for(u64 j=0;j<cap;++j){u32 x=v.word(u64(v.so)+s+j);if(x>n)return false;occupied+=x!=0;}
            if(occupied!=n)return false;
            for(u32 j=0;j<n;++j){u32 pos=static_cast<u32>(mix(v.word(u64(v.ko)+a+j)))&m;bool found=false;for(u64 probe=0;probe<cap;++probe){u32 x=v.word(u64(v.so)+s+pos);if(!x)break;if(x==j+1){found=true;break;}pos=(pos+1)&m;}if(!found)return false;}
            return true;
        };
        u64 next_key=0,next_local=0;
        for(u32 id=0;id<v.patterns;++id){u64 p=u64(v.po)+u64(id)*4;u32 a=v.word(p),n=v.word(p+1),s=v.word(p+2),m=v.word(p+3);if(a!=next_key||u64(a)+n>v.keys)return false;next_key+=n;if(!n){if(s||m)return false;continue;}u64 cap=u64(m)+1;if(cap!=std::bit_ceil(u64(n)*2)||s!=next_local||u64(s)+cap>v.slots)return false;next_local+=cap;
            if(workers==1 && !pattern_ok(id)) return false;
        }
        if(next_key!=v.keys||next_local!=v.slots)return false;
        if(workers>1 && !validate_ranges(v.patterns,[&](u32 first,u32 last) noexcept {
            for(u32 id=first;id<last;++id) if(!pattern_ok(id)) return false;
            return true;
        })) return false;
        // Sequential metadata, local hash shape and bitmap validation at bind.
        // The server must also call validate_targets before accepting the image.
        // No per-link global hash reconstruction at LOAD.
        u64 next_handle=0;
        for(u32 o=0;o<v.objects;++o){u64 b=u64(v.bo)+u64(o)*2;u32 id=v.word(b),a=v.word(b+1);if(id>=v.patterns||a!=next_handle)return false;u32 n=v.word(u64(v.po)+u64(id)*4+1);next_handle+=n;if(next_handle>v.links)return false;}
        if(next_handle!=v.links)return false;
        if(!validate_ranges(v.links,[&](u32 first,u32 last) noexcept {
            for(u32 j=first;j<last;++j){u32 h=v.word(u64(v.ho)+j);if(!h||h>v.links)return false;}
            return true;
        })) return false;
        u64 count=0;for(u32 i=0;i<v.bitmap;++i)count+=std::popcount(v.word(u64(v.lo)+i));if(count!=expected_live)return false;
        if(v.links%32&&v.bitmap&&(v.word(u64(v.lo)+v.bitmap-1)>>(v.links%32)))return false;
        *this=v;return true;
    }
    // Dense v33 only. Called after bind() and outer directory validation.
    // Each object WHO maps back to exactly one WHERE; every pattern has strictly
    // increasing keys. Matching every (WHO,key) against its original record
    // therefore forbids duplicate handles. The binding ranges partition exactly
    // links entries, so injectivity also proves complete WHERE coverage.
    // No temporary allocation, per-link hashing, or persisted format change.
    bool validate_targets(std::span<const std::byte> identities,
                          std::span<const std::byte> graph_identity,
                          std::span<const std::byte> records) const noexcept {
        if (!data || identities.size() != u64(objects)*4 ||
            records.size() != u64(links)*16 || graph_identity.size()%4)
            return false;
        // Validate even objects without links: duplicate WHO must not make
        // two separate instance ranges appear to own the same target.
        return validate_ranges(objects,[&](u32 first,u32 last) noexcept {
        for (u32 o=first; o<last; ++o) {
            const u32 who=get(identities.data()+u64(o)*4);
            const u32 slot=who&0x3fffffffu;
            if ((who>>30)!=3 || !slot || slot>=graph_identity.size()/4 ||
                get(graph_identity.data()+u64(slot)*4)!=(0x80000000u|(o+1)))
                return false;
            const u64 b=u64(bo)+u64(o)*2;
            const u32 id=word(b), begin=word(b+1);
            const u64 p=u64(po)+u64(id)*4;
            const u32 k=word(p), n=word(p+1);
            for (u32 j=0; j<n; ++j) {
                const u32 h=word(u64(ho)+begin+j);
                if (!h || h>links) return false;
                const auto* r=records.data()+u64(h-1)*16;
                if (get(r+8)!=who || get(r+12)!=word(u64(ko)+k+j))
                    return false;
            }
        }
        return true;
        });
    }
    bool live(u32 h)const noexcept{return data&&h&&h<=links&&((word(u64(lo)+(h-1)/32)>>((h-1)%32))&1u);}
    u32 lookup(u32 o,u32 member)const noexcept {
        if(!data||o>=objects)return 0;
        u64 b=u64(bo)+u64(o)*2;u32 id=word(b),a=word(b+1);u64 p=u64(po)+u64(id)*4;u32 k=word(p),n=word(p+1),s=word(p+2),m=word(p+3);if(!n)return 0;
        u32 pos=static_cast<u32>(mix(member))&m;for(u64 i=0;i<=m;++i){u32 j=word(u64(so)+s+pos);if(!j||j>n)return 0;if(word(u64(ko)+k+j-1)==member){u32 h=word(u64(ho)+a+j-1);return h&&h<=links?h:0;}pos=(pos+1)&m;}return 0;
    }
};
}
