#include "project/construction/binding_index.hpp"
#include <cassert>
#include <chrono>
#include <iostream>
#include <memory>
#include <random>
#include <unordered_map>
#include <vector>
using namespace cw::server::header_binding_index;
struct binding {
    std::uint32_t key=0, ordinal=0;
    std::unique_ptr<unsigned> payload;
    mutable unsigned validation=0;
};
using Index=index<binding>;
std::uint32_t key(const binding& b){return b.key;}
void require(bool b,const char* msg){if(!b)throw std::runtime_error(msg);}
int main(){
    constexpr std::uint32_t n=676955, groups=9861;
    std::vector<Index::prepared_item> prepared(n);
    std::unordered_multimap<std::uint32_t,std::uint32_t> oracle;
    std::mt19937 rng(20261206);
    for(std::uint32_t i=0;i<n;++i){
        auto& b=prepared[i].value;
        b.key=0x80000001u+((i%7==0)?0u:((rng()%groups)*23u));b.ordinal=i;
        b.payload=std::make_unique<unsigned>(i^0x5a5a);
        oracle.emplace(b.key,i);
    }
    const auto* original=prepared.data();Index compact;
    require(compact.adopt(prepared,key),"actual STL order unsupported");
    require(compact.active()&&compact.size()==n,"bad coverage");
    std::size_t visited=0;
    for(std::uint32_t i=0;i<groups;++i){
        const std::uint32_t k=0x80000001u+i*23u;
        auto [first,last]=oracle.equal_range(k);auto current=first;
        require(compact.count(k)==oracle.count(k)&&compact.contains(k)==(first!=last),"count parity");
        auto status=compact.each(k,0,[&](const binding& b){
            require(current!=last&&current->second==b.ordinal,"order mismatch");
            require(&b==&original[b.ordinal].value,"address instability");
            require(b.payload&&*b.payload==(b.ordinal^0x5a5a),"value mismatch");
            ++b.validation;++current;++visited;return 0;
        });
        require(status==0&&current==last,"range parity");
        compact.each(k,0,[](const binding& b){require(b.validation==1,"validation memo lost");return 0;});
    }
    require(visited==n,"all records visited");
    require(compact.count(0)==0&&compact.count(0x40000001)==0&&compact.count(0xc0000001)==0&&compact.count(0xbfffffff)==0,"invalid domain");
    int calls=0;require(compact.each(0x80000001,0,[&](const binding&){++calls;return 9;})==9&&calls==1,"early error");
    std::vector<Index::prepared_item> sparse(1);sparse[0].value.key=0xbfffffff;sparse[0].value.ordinal=7;
    Index fallback;require(!fallback.adopt(sparse,key)&&sparse.size()==1&&sparse[0].value.ordinal==7,"sparse fallback ownership");
    fallback.emplace(sparse[0].value.key,std::move(sparse[0].value));
    require(fallback.contains(0xbfffffff)&&fallback.each(0xbfffffff,0,[](const binding& b){return b.ordinal==7?0:1;})==0,"legacy fallback");
    std::vector<Index::prepared_item> empty;Index empty_index;
    require(!empty_index.adopt(empty,key)&&!empty_index.active()&&empty_index.count(0x80000001)==0,"empty fallback");
    std::cout<<"FIXTURE_PASS records="<<visited<<" groups="<<compact.groups()<<" slots="<<compact.slots()<<" bytes="<<compact.index_bytes()<<" order="<<compact.order()<<"\n";
}
