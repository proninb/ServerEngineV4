/* PUBLISH-local binding index. Values retain prepared vector ownership.
 * Native named Type payload selects a CSR range; ordinals preserve the library's
 * actual equal_range order. No Graph mutation, new identity, or persisted format.
 */
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace cw::server::header_binding_index {
enum class order_kind: unsigned { unsupported=0, forward=1, reverse=2 };
// Check insertion order after many automatic rehashes on the installed STL.
// The regression fixture independently verifies every range, including rehashes.
inline order_kind library_order() {
    std::unordered_multimap<std::uint32_t,std::uint32_t> probe;
    constexpr std::uint32_t count=1024, keys=61;
    for(std::uint32_t i=0;i<count;++i)probe.emplace(0x80000001u+i%keys,i);
    bool forward=true,reverse=true;
    for(std::uint32_t k=0;k<keys;++k){
        const auto [b,e]=probe.equal_range(0x80000001u+k);
        auto next=k;auto prev=k+(count-1-k)/keys*keys;
        std::uint32_t n=0;
        for(auto i=b;i!=e;++i,++n){forward &= i->second==next;reverse &= i->second==prev;next+=keys;prev-=keys;}
        if(n!=(count-1-k)/keys+1)return order_kind::unsupported;
    }
    return forward?order_kind::forward:reverse?order_kind::reverse:order_kind::unsupported;
}

template<class Value>
class index final {
public:
    struct prepared_item {Value value{};std::string_view error{};};
private:
    struct range {std::uint32_t begin=0,end=0;};
    static constexpr std::uint32_t mask=0x3fffffffu,named=0x80000000u;
    static constexpr std::uint32_t max_slot=4u*1024u*1024u;
    std::unordered_multimap<std::uint32_t,Value> legacy;
    std::vector<prepared_item> items;
    std::vector<range> ranges;
    std::vector<std::uint32_t> ordinals;
    order_kind ordering=order_kind::unsupported;
    std::size_t groups_value=0;
    bool active_value=false;
    static bool valid_key(std::uint32_t key) noexcept {
        return (key&~mask)==named && (key&mask)>0 && (key&mask)<=max_slot;
    }
    range lookup(std::uint32_t key) const noexcept {
        if(!valid_key(key)||(key&mask)>=ranges.size())return {};
        return ranges[key&mask];
    }
public:
    void emplace(std::uint32_t key,Value&& value){legacy.emplace(key,std::move(value));}
    // False means no mutation of prepared: caller retains the original path.
    // Exceptions fail the enclosing construction before any replay is emitted.
    template<class Key>
    bool adopt(std::vector<prepared_item>& prepared,Key key) {
        if(active_value||!legacy.empty()||prepared.empty()||prepared.size()>UINT32_MAX)return false;
        std::uint32_t largest=0;
        for(const auto& item:prepared){const auto k=key(item.value);if(!valid_key(k))return false;largest=(std::max)(largest,k&mask);}
        const auto selected=library_order();if(selected==order_kind::unsupported)return false;
        std::vector<range> offsets(static_cast<std::size_t>(largest)+1);
        for(const auto& item:prepared)++offsets[key(item.value)&mask].end;
        std::uint32_t pos=0;std::size_t groups=0;
        for(auto& r:offsets){const auto count=r.end;r.begin=r.end=pos;pos+=count;if(count)++groups;}
        if(pos!=prepared.size())throw std::logic_error("binding CSR count");
        std::vector<std::uint32_t> order(prepared.size());
        const auto add=[&](std::size_t i){auto& r=offsets[key(prepared[i].value)&mask];order[r.end++]=static_cast<std::uint32_t>(i);};
        if(selected==order_kind::forward){for(std::size_t i=0;i<prepared.size();++i)add(i);}
        else {for(std::size_t i=prepared.size();i>0;--i)add(i-1);}
        items=std::move(prepared);ranges=std::move(offsets);ordinals=std::move(order);
        ordering=selected;groups_value=groups;active_value=true;return true;
    }
    std::size_t count(std::uint32_t key) const {
        if(!active_value)return legacy.count(key);
        const auto r=lookup(key);return r.end-r.begin;
    }
    bool contains(std::uint32_t key) const {return active_value?count(key)!=0:legacy.contains(key);}
    // Each binding has a stable address until the index is destroyed. The
    // mutable validation memo is the same Value as in the original path.
    template<class Status,class Visit>
    Status each(std::uint32_t key,Status success,Visit&& visit) const {
        if(active_value){const auto r=lookup(key);for(auto i=r.begin;i<r.end;++i){auto s=visit(items[ordinals[i]].value);if(s!=success)return s;}}
        else {const auto [b,e]=legacy.equal_range(key);for(auto i=b;i!=e;++i){auto s=visit(i->second);if(s!=success)return s;}}
        return success;
    }
    bool active() const noexcept{return active_value;}
    std::size_t size() const noexcept{return active_value?items.size():legacy.size();}
    std::size_t groups() const noexcept{return groups_value;}
    std::size_t slots() const noexcept{return ranges.size();}
    std::size_t index_bytes() const noexcept{return ranges.capacity()*sizeof(range)+ordinals.capacity()*sizeof(std::uint32_t);}
    std::size_t prepared_bytes() const noexcept{return items.capacity()*sizeof(prepared_item);}
    unsigned order() const noexcept{return static_cast<unsigned>(ordering);}
};
}
