#include <SimTask.hpp>
#include <cstdint>
struct U_BLOCK { int Order; };
using U_REAL = float;
template<class T> struct U_MOVE : U_BLOCK { T Value; };
static int* init_count=nullptr;
static int* main_count=nullptr;
static int* done_count=nullptr;
static int* verified=nullptr;
static int* scalar(const char* name) {
    const auto v=SimTask::getvar(name);
    return v && v.size==sizeof(int)?static_cast<int*>(v.address):nullptr;
}
void TASKINIT() {
    init_count=scalar("InitCount");main_count=scalar("MainCount");done_count=scalar("DoneCount");verified=scalar("Verified");
    if(init_count)++*init_count;
    const auto moves=SimTask::getvars<U_MOVE<U_REAL>>();
    const auto blocks=SimTask::getvars<U_BLOCK>();
    const auto bases=SimTask::getvars<U_MOVE<U_REAL>,U_BLOCK>();
    auto* a=static_cast<U_MOVE<U_REAL>*>(SimTask::object_address("A"));
    const bool ok=init_count && main_count && done_count && verified && a && moves.size()==1 && moves[0]==a &&
        blocks.size()==1 && bases.size()==1 && blocks[0]==static_cast<U_BLOCK*>(a) && bases[0]==blocks[0] &&
        SimTask::type_id<U_MOVE<U_REAL>>()==SimTask::block_type_id("U_MOVE<float>") && SimTask::block_count()==1;
    if(verified)*verified=ok?1:-1;
}
int TASKMAIN(){if(!verified || *verified!=1 || !main_count)return TASK_FAIL;++*main_count;return TASK_OK;}
void TASKDONE(){if(done_count)++*done_count;}
