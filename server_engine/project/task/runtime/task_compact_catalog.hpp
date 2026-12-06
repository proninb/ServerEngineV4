#pragma once

// VAR3 is an ephemeral Task IPC format, not compiled.bin or Runtime ABI.
#include "task_variables.hpp"
#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <vector>

namespace cw::server::task_runtime::compact {
inline constexpr std::uint32_t magic = 0x33524156; // VAR3
inline constexpr std::uint64_t footer_magic = 0x33544143574f4343ull;
inline constexpr std::uint32_t none = UINT32_MAX;
struct slice { std::uint32_t offset = 0, size = 0; };
enum class kind : std::uint8_t { leaf, record, array, reference, qualified };
struct shape {
    slice name, cpp;
    std::uint64_t bytes = 0, count = 0, type_id = 0;
    std::uint32_t child = none, first = 0, edges = 0;
    kind form = kind::leaf;
    std::uint8_t scalar = 0;
    std::uint16_t reserved = 0;
};
struct edge {
    std::uint64_t offset = 0;
    slice name;
    std::uint32_t child = none;
    std::int32_t origin = 0;
    std::uint8_t base = 0, indexed = 0, reserved[6]{};
};
struct root {
    std::uint64_t offset = 0;
    slice name;
    std::uint32_t type = none, reserved = 0;
};
struct range { std::uint64_t offset = 0, count = 0; };
struct footer {
    std::uint64_t magic = footer_magic;
    range names, shapes, edges, roots, root_order;
};
static_assert(sizeof(shape) == 56 && sizeof(edge) == 32 && sizeof(root) == 24 && sizeof(footer) == 88);
struct location { std::uint64_t offset = 0; std::uint32_t type = none; std::int32_t origin = 0; };
struct variable { std::uint64_t offset = 0; std::uint8_t size = 0; };
struct block { std::uint64_t address, order, type_id; };

template<class T> T read(const std::byte* p) noexcept { T v{}; std::memcpy(&v,p,sizeof v); return v; }

inline bool encode(std::string_view names,
    std::span<const shape> shapes, std::span<const edge> edges, std::span<const root> roots,
    std::span<const std::uint32_t> order, std::vector<std::byte>& out) {
    if (names.size() > UINT32_MAX || shapes.size() >= none ||
        edges.size() >= none || roots.size() >= none || roots.size()!=order.size()) return false;
    footer f;
    std::vector<std::byte> image;
    {
        std::size_t total=sizeof(variable_catalog_header);
        const auto add=[&](std::size_t n,std::size_t stride) {
            if(total>image.max_size()||n>(image.max_size()-total)/stride)return false;
            total+=n*stride;return true;
        };
        if(!add(names.size(),1)||!add(shapes.size(),sizeof(shape))||!add(edges.size(),sizeof(edge))||
            !add(roots.size(),sizeof(root))||!add(order.size(),sizeof(std::uint32_t))||!add(1,sizeof(footer)))return false;
        image.reserve(total);
    }
    auto append = [&](range& r, const void* p, std::size_t n, std::size_t stride) {
        if (n > (image.max_size()-image.size())/stride) return false;
        r={image.size(),n}; const auto at=image.size(); image.resize(at+n*stride);
        if(n) std::memcpy(image.data()+at,p,n*stride); return true;
    };
    range unused;
    image.resize(sizeof(variable_catalog_header));
    if(!append(f.names,names.data(),names.size(),1) || !append(f.shapes,shapes.data(),shapes.size(),sizeof(shape)) ||
       !append(f.edges,edges.data(),edges.size(),sizeof(edge)) || !append(f.roots,roots.data(),roots.size(),sizeof(root)) ||
       !append(f.root_order,order.data(),order.size(),sizeof(std::uint32_t)) || !append(unused,&f,1,sizeof f)) return false;
    variable_catalog_header h{magic,0,image.size()};
    std::memcpy(image.data(),&h,sizeof h); out.swap(image); return true;
}

class view {
    std::span<const std::byte> image, memory;
    variable_catalog_header h{}; footer f{};
    bool ok = false;
    template<class T> T at(range r, std::uint64_t i) const noexcept { return read<T>(image.data()+r.offset+i*sizeof(T)); }
    shape type(std::uint32_t i) const noexcept { return at<shape>(f.shapes,i); }
    edge field(std::uint32_t i) const noexcept { return at<edge>(f.edges,i); }
    root object(std::uint32_t i) const noexcept { return at<root>(f.roots,i); }
    bool within(std::uint64_t off,std::uint64_t bytes=1) const noexcept { return off<memory.size() && bytes<=memory.size()-off; }
    bool advance(location& loc,std::uint64_t delta,std::uint32_t next,std::int32_t origin=0) const noexcept {
        if(next>=f.shapes.count || delta>UINT64_MAX-loc.offset || !within(loc.offset+delta)) return false;
        loc={loc.offset+delta,next,origin}; return true;
    }
    bool normalize(location& loc) const noexcept {
        for(unsigned depth=0;depth<128;++depth) {
            if(loc.type>=f.shapes.count || !within(loc.offset)) return false;
            const auto s=type(loc.type);
            if(s.form==kind::qualified) {loc.type=s.child; continue;}
            if(s.form!=kind::reference) return true;
            if((s.bytes!=4 && s.bytes!=8)||!within(loc.offset,s.bytes)) return false;
            std::uint64_t ptr=0; std::memcpy(&ptr,memory.data()+loc.offset,static_cast<std::size_t>(s.bytes));
            const auto base=reinterpret_cast<std::uintptr_t>(memory.data());
            if(ptr<base || ptr-base>=memory.size()) return false;
            loc={ptr-base,s.child,0};
        }
        return false;
    }
    bool member(location loc,std::string_view name,bool indexed,location& out,unsigned depth=0) const noexcept {
        if(depth>=128 || !normalize(loc)) return false;
        auto s=type(loc.type); if(s.form!=kind::record) return false;
        // Preserve legacy base-before-member lookup for duplicate spellings.
        for(std::uint32_t j=0;j<s.edges;++j) {
            auto e=field(s.first+j); if(!e.base) continue;
            auto next=loc; if(advance(next,e.offset,e.child) && member(next,name,indexed,out,depth+1)) return true;
        }
        for(std::uint32_t j=0;j<s.edges;++j) {
            auto e=field(s.first+j); if(e.base || (indexed?!e.indexed:text(e.name)!=name)) continue;
            auto next=loc; if(advance(next,e.offset,e.child,e.indexed?e.origin:0)){out=next;return true;}
        }
        return false;
    }
    bool find_root(std::string_view key,location& loc) const noexcept {
        std::uint64_t lo=0,hi=f.root_order.count;
        while(lo<hi){auto m=lo+(hi-lo)/2; auto r=object(at<std::uint32_t>(f.root_order,m)); if(text(r.name)<key)lo=m+1;else hi=m;}
        if(lo==f.root_order.count)return false;
        auto r=object(at<std::uint32_t>(f.root_order,lo)); if(text(r.name)!=key)return false;
        loc={r.offset,r.type,0};return true;
    }
    bool path(std::string_view name,location& loc) const noexcept {
        if(!ok)return false;
        if(name.starts_with("::"))name.remove_prefix(2);
        // Try exact root first, then the longest matching qualified root.
        auto n=name.size();
        while(!find_root(name.substr(0,n),loc)) {
            if(!n)return false; auto p=name.substr(0,n).find_last_of(".["); if(p==std::string_view::npos)return false; n=p;
        }
        name.remove_prefix(n);
        while(!name.empty()) {
            if(!normalize(loc))return false;
            auto s=type(loc.type);
            if(name.front()=='[') {
                if(s.form==kind::record){location indexed; if(!member(loc,{},true,indexed))return false;loc=indexed;if(!normalize(loc))return false;s=type(loc.type);}
                if(s.form!=kind::array)return false;
                auto end=name.find(']'); if(end==std::string_view::npos || end==1)return false;
                std::int64_t i=0; auto digits=name.substr(1,end-1); auto p=std::from_chars(digits.data(),digits.data()+digits.size(),i);
                if(p.ec!=std::errc{} || p.ptr!=digits.data()+digits.size() || i<loc.origin)return false;
                const auto relative=static_cast<std::uint64_t>(i)-static_cast<std::uint64_t>(static_cast<std::int64_t>(loc.origin));
                if(relative>=s.count || s.child>=f.shapes.count)return false;
                auto stride=type(s.child).bytes; if(!stride || relative>UINT64_MAX/stride || !advance(loc,relative*stride,s.child))return false;
                name.remove_prefix(end+1);
            } else if(name.front()=='.') {
                name.remove_prefix(1); auto end=name.find_first_of(".["); auto key=name.substr(0,end); if(key.empty())return false;
                location next; if(!member(loc,key,false,next))return false;loc=next;name.remove_prefix(key.size());
            } else return false;
        }
        return normalize(loc);
    }
    // Skip subtrees that cannot contain the requested view. Cache by shape,
    // independent of object count and array extent. References are not traversed.
    bool reachable(std::uint32_t id,std::string_view filter,bool cpp,std::vector<std::uint8_t>& memo,unsigned depth=0) const {
        if(id>=f.shapes.count || depth>=128)return false;
        auto& state=memo[id]; if(state)return state==2;state=1;
        auto s=type(id); bool hit=false;
        if(s.form!=kind::reference) {
            if(s.form!=kind::qualified) hit=filter.empty() || (text(s.name)==filter || (cpp && s.cpp.size && text(s.cpp)==filter));
            if(!hit && (s.form==kind::array || s.form==kind::qualified))hit=reachable(s.child,filter,cpp,memo,depth+1);
            if(!hit && s.form==kind::record) for(std::uint32_t i=0;i<s.edges && !hit;++i)hit=reachable(field(s.first+i).child,filter,cpp,memo,depth+1);
        }
        state=hit?2:3;return hit;
    }
    template<class Visit> bool walk(std::uint32_t id,std::uint64_t off,std::uint32_t concrete,std::uint64_t whole,bool base,
        std::string_view filter,bool cpp,std::vector<std::uint8_t>& memo,Visit& visit,unsigned depth=0) const {
        if(depth>=128 || id>=f.shapes.count || !within(off))return false;
        if(!reachable(id,filter,cpp,memo))return true;
        auto s=type(id);
        if(s.form==kind::qualified)return walk(s.child,off,concrete,whole,base,filter,cpp,memo,visit,depth+1);
        if(!base){concrete=id;whole=off;}
        if(concrete>=f.shapes.count || (s.bytes && !within(off,s.bytes)))return false;
        if(!visit(s,type(concrete),off,whole))return false;
        if(s.form==kind::record) {
            for(std::uint32_t i=0;i<s.edges;++i){auto e=field(s.first+i);if(!reachable(e.child,filter,cpp,memo))continue;
                if(e.offset>UINT64_MAX-off || !walk(e.child,off+e.offset,concrete,whole,e.base!=0,filter,cpp,memo,visit,depth+1))return false;}
        } else if(s.form==kind::array && reachable(s.child,filter,cpp,memo)) {
            auto stride=type(s.child).bytes;if(!stride || s.count>(memory.size()-off)/stride)return false;
            for(std::uint64_t i=0;i<s.count;++i)if(!walk(s.child,off+i*stride,none,0,false,filter,cpp,memo,visit,depth+1))return false;
        }
        return true;
    }
    template<class Visit> bool enumerate(std::string_view filter,bool cpp,Visit& visit) const {
        if(!ok)return false;std::vector<std::uint8_t> memo(static_cast<std::size_t>(f.shapes.count));
        for(std::uint64_t i=0;i<f.roots.count;++i){auto r=object(static_cast<std::uint32_t>(i));if(!walk(r.type,r.offset,none,0,false,filter,cpp,memo,visit))return false;}return true;
    }
public:
    view()=default;
    view(std::span<const std::byte> bytes,std::span<const std::byte> runtime) noexcept : image(bytes),memory(runtime) {
        if(image.size()<sizeof h+sizeof f)return;h=read<variable_catalog_header>(image.data());
        if(h.magic!=magic || h.count!=0 || h.size>image.size() || h.size<sizeof h+sizeof f)return;
        image=image.first(static_cast<std::size_t>(h.size));f=read<footer>(image.data()+image.size()-sizeof f);
        if(f.magic!=footer_magic)return;
        std::uint64_t next=sizeof h,end=image.size()-sizeof f;
        auto section=[&](range r,std::uint64_t stride){if(next>end || r.offset!=next || r.count>(end-next)/stride)return false;next+=r.count*stride;return true;};
        if(!section(f.names,1)||!section(f.shapes,sizeof(shape))||!section(f.edges,sizeof(edge))||!section(f.roots,sizeof(root))||!section(f.root_order,4)||next!=end||f.root_order.count!=f.roots.count||f.shapes.count>=none||f.edges.count>=none||f.roots.count>=none)return;
        auto valid_slice=[&](slice s){return s.offset<=f.names.count && s.size<=f.names.count-s.offset;};
        for(std::uint64_t i=0;i<f.shapes.count;++i){auto s=type(static_cast<std::uint32_t>(i));if(!valid_slice(s.name)||!valid_slice(s.cpp)||s.first>f.edges.count||s.edges>f.edges.count-s.first||s.form>kind::qualified||((s.form==kind::array||s.form==kind::reference||s.form==kind::qualified)&&s.child>=f.shapes.count))return;
            if(s.form==kind::array){auto stride=type(s.child).bytes;if(!stride||s.count>UINT64_MAX/stride||s.bytes!=s.count*stride)return;}
            if(s.form==kind::qualified && s.bytes!=type(s.child).bytes)return;
            if(s.form==kind::reference && s.bytes!=4 && s.bytes!=8)return;
            if(s.reserved || (s.scalar && s.scalar>s.bytes))return;}
        for(std::uint64_t i=0;i<f.edges.count;++i){auto e=field(static_cast<std::uint32_t>(i));if(e.child>=f.shapes.count||!valid_slice(e.name)||e.base>1||e.indexed>1)return;}
        for(std::uint64_t i=0;i<f.roots.count;++i){auto r=object(static_cast<std::uint32_t>(i));if(r.type>=f.shapes.count||!valid_slice(r.name)||!within(r.offset)||at<std::uint32_t>(f.root_order,i)>=f.roots.count)return;
            if(type(r.type).bytes&&!within(r.offset,type(r.type).bytes))return;}
        for(std::uint64_t i=1;i<f.root_order.count;++i){auto a=object(at<std::uint32_t>(f.root_order,i-1));auto b=object(at<std::uint32_t>(f.root_order,i));if(text(a.name)>text(b.name))return;}
        ok=true;
    }
    bool valid() const noexcept{return ok;}
    std::uint64_t root_count() const noexcept{return ok?f.roots.count:0;}
    std::uint64_t shape_count() const noexcept{return ok?f.shapes.count:0;}
    std::uint64_t name_bytes() const noexcept{return ok?f.names.count:0;}
    std::string_view text(slice s) const noexcept {if(s.offset>f.names.count||s.size>f.names.count-s.offset)return {};return {reinterpret_cast<const char*>(image.data()+f.names.offset+s.offset),s.size};}
    bool address(std::string_view name,std::uint64_t& offset) const noexcept {location loc;if(!path(name,loc))return false;offset=loc.offset;return true;}
    bool getvar(std::string_view name,variable& out) const noexcept {
        if(!ok)return false;if(name.starts_with("::"))name.remove_prefix(2);
        location loc;if(!path(name,loc))return false;auto s=type(loc.type);
        if(!s.scalar || !within(loc.offset,s.scalar))return false;out={loc.offset,s.scalar};return true;
    }
    bool group(std::string_view concrete,std::string_view base,std::vector<std::uint64_t>& out) const {
        bool cpp=base=="@cpp";auto filter=cpp?concrete:(!base.empty()?base:concrete);
        auto visit=[&](shape v,shape c,std::uint64_t off,std::uint64_t){auto vn=text(v.name),cn=text(c.name);bool same=vn==cn;
            bool hit=cpp?(same&&!concrete.empty()&&text(c.cpp)==concrete):base.empty()?(same&&(concrete.empty()||cn==concrete)):(vn==base&&(concrete.empty()||cn==concrete));if(hit)out.push_back(off);return true;};
        out.clear();return enumerate(filter,cpp,visit);
    }
    // Canonical C++ names may intentionally identify several PLC aliases.
    // Match spelling and physical size; no process-local RTTI or hash-only match.
    bool typed_group(std::string_view concrete,std::string_view view_name,
        std::size_t concrete_size,std::size_t view_size,std::vector<std::uint64_t>& out) const {
        auto matches=[&](shape s,std::string_view key){return text(s.name)==key || (s.cpp.size && text(s.cpp)==key);};
        if(view_name.empty() || !view_size)return false;
        auto visit=[&](shape v,shape c,std::uint64_t off,std::uint64_t){
            if(matches(v,view_name) && v.bytes==view_size &&
                (concrete.empty() || (matches(c,concrete) && c.bytes==concrete_size))) out.push_back(off);
            return true;
        };
        out.clear();return enumerate(view_name,true,visit);
    }
    bool blocks(std::vector<block>& out) const {
        auto visit=[&](shape v,shape c,std::uint64_t off,std::uint64_t whole){if(text(v.name)=="U_BLOCK")out.push_back({whole,off,c.type_id});return true;};
        out.clear();if(!enumerate("U_BLOCK",false,visit))return false;
        std::stable_sort(out.begin(),out.end(),[](auto a,auto b){return a.type_id<b.type_id;});return true;
    }
};
}
