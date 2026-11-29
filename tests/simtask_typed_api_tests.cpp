#include "../simtask/include/SimTask.hpp"
#include <iostream>
#include <stdexcept>
#include <type_traits>

struct U_BLOCK { int Order; };
using U_REAL = float;
template<class T> struct U_MOVE : U_BLOCK { T Value; };
struct Other { int x; };
struct Multiple : Other, U_BLOCK {};
static U_MOVE<U_REAL> move;
static Multiple multiple;
static int calls = 0;
static bool attached = false;
namespace SimTask {
void* SharedMemory() noexcept { return attached ? &move : nullptr; }
std::vector<void*> detail::typed_group(std::string_view concrete,std::string_view view,std::size_t concrete_size,std::size_t view_size) {
    ++calls;
    if(view=="U_MOVE<float>" && concrete.empty() && view_size==sizeof(move))return {&move};
    if(view=="U_BLOCK" && concrete.empty() && view_size==sizeof(U_BLOCK))return {static_cast<U_BLOCK*>(&move),static_cast<U_BLOCK*>(&multiple)};
    if(view=="U_BLOCK" && concrete=="Multiple" && concrete_size==sizeof(Multiple) && view_size==sizeof(U_BLOCK))return {static_cast<U_BLOCK*>(&multiple)};
    throw std::runtime_error("wrong canonical keys or sizes");
}
}
static_assert(SimTask::detail::type_key<U_MOVE<U_REAL>>() == "U_MOVE<float>");
static_assert(SimTask::type_id<U_MOVE<U_REAL>>() == SimTask::block_type_id("U_MOVE<float>"));
static_assert(std::is_same_v<decltype(SimTask::getvars<U_MOVE<U_REAL>>()),std::span<U_MOVE<U_REAL>* const>>);
static_assert(std::is_same_v<decltype(SimTask::getvars<Multiple,U_BLOCK>()),std::span<U_BLOCK* const>>);
int main(){
    if(!SimTask::getvars<U_BLOCK>().empty() || calls!=0)return 1;
    attached=true;
    const auto moves=SimTask::getvars<U_MOVE<U_REAL>>();
    const auto blocks=SimTask::getvars<U_BLOCK>();
    const auto base=SimTask::getvars<Multiple,U_BLOCK>();
    if(moves.size()!=1 || moves[0]!=&move || blocks.size()!=2 || blocks[1]!=static_cast<U_BLOCK*>(&multiple) || base.size()!=1 || base[0]!=static_cast<U_BLOCK*>(&multiple))return 2;
    if(SimTask::getvars<U_BLOCK>().data()!=blocks.data() || calls!=3)return 3;
    std::cout<<"SIMTASK TYPED API PASS\n";
}
