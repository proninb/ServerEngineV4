#include "project/task/runtime/task_compact_catalog.hpp"
#include "project/task/runtime/task_catalog_cache_record.hpp"
#include <iostream>
#include <stdexcept>
#include <map>

namespace cc = cw::server::task_runtime::compact;
using namespace cw::server::task_runtime;
static void require(bool ok,const char* msg){if(!ok)throw std::runtime_error(msg);}


static void cache_record_test() {
    namespace cache = cw::server::task_runtime::catalog_cache;
    // Deterministic test digest; production uses BCrypt SHA-256, not this stub.
    auto hash=[](std::span<const std::byte> data) {
        cache::digest result{};
        std::uint64_t h=14695981039346656037ull;
        for(auto byte:data) h=(h^std::to_integer<unsigned>(byte))*1099511628211ull;
        std::memcpy(result.data(),&h,sizeof h);return result;
    };
    std::vector<std::byte> memory(64), payload;
    cc::shape s; s.name={0,3}; s.bytes=4; s.scalar=4;
    cc::root r{8,{3,1},0}; std::uint32_t order=0;
    require(cc::encode("intX",std::span{&s,1},{},std::span{&r,1},std::span{&order,1},payload),"cache fixture encode");
    cache::digest key{}; key[0]=std::byte{7};
    cache::record h;h.key=key;h.bytes=payload.size();h.payload_sha=hash(payload);
    std::vector<std::byte> disk(sizeof h+payload.size());
    std::memcpy(disk.data(),&h,sizeof h);std::memcpy(disk.data()+sizeof h,payload.data(),payload.size());
    const auto valid=[&](const auto& input,const auto& k){return cache::validate(input,k,memory,hash);};
    require(valid(disk,key).size()==payload.size(),"cache hit");
    auto wrong=key;wrong[1]=std::byte{1};require(valid(disk,wrong).empty(),"cache key mismatch");
    auto changed=disk;changed.back()^=std::byte{1};require(valid(changed,key).empty(),"cache payload corruption");
    changed=disk;changed.pop_back();require(valid(changed,key).empty(),"cache truncation");
    changed=disk;changed.push_back(std::byte{});require(valid(changed,key).empty(),"cache trailing bytes");
    changed=disk;auto old=h;old.schema++;std::memcpy(changed.data(),&old,sizeof old);require(valid(changed,key).empty(),"cache schema mismatch");
    changed=disk;changed[sizeof h]^=std::byte{1};old=h;old.payload_sha=hash(std::span<const std::byte>(changed).subspan(sizeof h));std::memcpy(changed.data(),&old,sizeof old);
    require(valid(changed,key).empty(),"cache valid digest invalid VAR3");
}

int main(){try{
    cache_record_test();
    std::vector<std::byte> memory(1024);
    std::string names;
    std::map<std::string,cc::slice> strings;
    auto name=[&](std::string s){if(auto i=strings.find(s);i!=strings.end())return i->second;cc::slice r{static_cast<std::uint32_t>(names.size()),static_cast<std::uint32_t>(s.size())};names+=s;strings.emplace(std::move(s),r);return r;};
    std::vector<cc::shape> s(10);
    std::vector<cc::edge> e;
    auto leaf=[&](int i,std::string n,int bytes,int scalar=0){s[i].name=name(n);s[i].bytes=bytes;s[i].scalar=static_cast<std::uint8_t>(scalar);s[i].type_id=task_object_name_hash(n);};
    auto record=[&](int i,std::string n,int bytes,std::initializer_list<cc::edge> fields){leaf(i,n,bytes);s[i].form=cc::kind::record;s[i].first=static_cast<std::uint32_t>(e.size());s[i].edges=static_cast<std::uint32_t>(fields.size());e.insert(e.end(),fields);};
    auto field=[&](std::uint64_t off,std::string n,std::uint32_t type,int origin=0,bool indexed=false,bool base=false){cc::edge r;r.offset=off;r.name=name(n);r.child=type;r.origin=origin;r.indexed=indexed;r.base=base;return r;};
    leaf(0,"U_INT",2,2);leaf(1,"char",1,1);leaf(2,"array(char,32)",32);s[2].form=cc::kind::array;s[2].child=1;s[2].count=32;
    leaf(3,"array(U_INT,4)",8);s[3].form=cc::kind::array;s[3].child=0;s[3].count=4;
    record(4,"U_BLOCK",8,{field(0,"Order",0)});
    record(5,"Indexed",8,{field(0,"values",3,-2,true)});
    leaf(6,"U_INT&",8);s[6].form=cc::kind::reference;s[6].child=0;
    record(7,"Block<U_INT>",64,{field(8,"",4,0,false,true),field(16,"Name",2),field(48,"Data",5),field(56,"Ref",6)});
    s[7].cpp=name("Block<short>");s[7].type_id=task_object_name_hash("Block<short>");
    leaf(8,"array(Block<U_INT>,2)",128);s[8].form=cc::kind::array;s[8].child=7;s[8].count=2;
    leaf(9,"const U_INT",2);s[9].form=cc::kind::qualified;s[9].child=0;
    std::vector<cc::root> roots{{64,name("plant::B"),7},{256,name("Array"),8},{512,name("Signal"),9}};
    std::vector<std::uint32_t> order{1,2,0};
    std::sort(order.begin(),order.end(),[&](auto a,auto b){return std::string_view(names).substr(roots[a].name.offset,roots[a].name.size)<std::string_view(names).substr(roots[b].name.offset,roots[b].name.size);});
    auto ptr=reinterpret_cast<std::uintptr_t>(memory.data()+512);std::memcpy(memory.data()+120,&ptr,8);
    std::vector<std::byte> image;
    require(cc::encode(names,s,e,roots,order,image),"encode");
    cc::view view(image,memory);require(view.valid(),"view");
    cc::variable value;std::uint64_t off=0;
    require(view.getvar("::plant::B.Name[31]",value)&&value.offset==111&&value.size==1,"array member");
    require(!view.getvar("plant::B.Name[32]",value),"array OOB");
    require(view.getvar("plant::B.Data[-2]",value)&&value.offset==112&&value.size==2,"indexed lower");
    require(view.getvar("plant::B.Data[1]",value)&&value.offset==118,"indexed upper");
    require(!view.getvar("plant::B.Data[1].15",value),"reject numeric bit selector");
    require(!view.getvar("plant::B.Data[2]",value)&&!view.getvar("plant::B.Data[-3]",value),"indexed OOB");
    require(view.getvar("plant::B.Order",value)&&value.offset==72,"base member");
    require(view.getvar("plant::B.Ref",value)&&value.offset==512&&value.size==2,"ref location");
    require(!view.getvar("plant::B.BitInput",value),"no synthetic alias");
    require(!view.getvar("Signal.0",value)&&view.getvar("Signal",value)&&value.offset==512,"native scalar only");
    require(view.address("Array[1]",off)&&off==320,"array of blocks");
    require(!view.address("Array[-1]",off),"negative zero-based index");
    std::vector<std::uint64_t> offsets;
    require(view.group("Block<U_INT>","",offsets)&&offsets==std::vector<std::uint64_t>{64,256,320},"concrete group");
    require(view.group("Block<U_INT>","U_BLOCK",offsets)&&offsets==std::vector<std::uint64_t>{72,264,328},"base group");
    require(view.group("","U_BLOCK",offsets)&&offsets==std::vector<std::uint64_t>{72,264,328},"base-only group");
    require(view.group("Block<short>","@cpp",offsets)&&offsets==std::vector<std::uint64_t>{64,256,320},"cpp group");
    require(view.group("char","",offsets)&&offsets.size()==96,"scalar array enumeration preserved");
    require(view.group("no_such_type","",offsets)&&offsets.empty(),"unknown group");
    require(view.typed_group("","U_BLOCK",0,8,offsets)&&offsets==std::vector<std::uint64_t>{72,264,328},"typed all base views");
    require(view.typed_group("Block<short>","U_BLOCK",64,8,offsets)&&offsets==std::vector<std::uint64_t>{72,264,328},"typed concrete/base");
    require(view.typed_group("","Block<short>",0,64,offsets)&&offsets==std::vector<std::uint64_t>{64,256,320},"typed specialization");
    require(view.typed_group("","U_BLOCK",0,4,offsets)&&offsets.empty(),"typed ABI mismatch");
    std::vector<cc::block> blocks;require(view.blocks(blocks)&&blocks.size()==3&&blocks[0].address==64&&blocks[0].order==72&&blocks[0].type_id==task_object_name_hash("Block<short>"),"typed dispatch");
    // No expansion on the producer or on a filtered query, even for huge arrays.
    auto original_size=image.size();s[2].count=100000000;s[2].bytes=100000000;
    require(cc::encode(names,s,e,roots,order,image)&&image.size()==original_size,"extent-independent catalog size");
    // The synthetic runtime is intentionally too short for the new extent.
    // Producer size is independent of extent; reader still checks runtime bounds
    // when a path or group accesses the array.
    cc::view huge(image,memory);require(huge.valid()&&!huge.getvar("plant::B.Name[99999999]",value),"huge out-of-range path");
    // Restore realistic runtime shape before querying matching elements.
    s[2].count=32;s[2].bytes=32;require(cc::encode(names,s,e,roots,order,image),"restore");
    auto corrupt=image;auto old=cc::read<variable_catalog_header>(corrupt.data());old.magic=0x32524156;std::memcpy(corrupt.data(),&old,sizeof old);require(!cc::view(corrupt,memory).valid(),"reject previous IPC format");
    corrupt=image;corrupt.pop_back();require(!cc::view(corrupt,memory).valid(),"truncated image");
    corrupt=image;auto f=cc::read<cc::footer>(image.data()+image.size()-sizeof(cc::footer));f.edges.offset+=1;std::memcpy(corrupt.data()+corrupt.size()-sizeof f,&f,sizeof f);require(!cc::view(corrupt,memory).valid(),"invalid footer");
    ptr=0;std::memcpy(memory.data()+120,&ptr,8);cc::view broken(image,memory);require(!broken.getvar("plant::B.Ref",value),"null reference");
    std::cout<<"TASK COMPACT CATALOG SELFTEST PASS\n";return 0;
}catch(const std::exception& ex){std::cerr<<ex.what()<<'\n';return 1;}}
