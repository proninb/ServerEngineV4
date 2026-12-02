#include "../publish_production_options.hpp"
#pragma once
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstddef>
#include <cstring>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <ctime>
#endif
namespace runtime_plan_profile01 {
inline bool flag(const char* name) noexcept {
#ifdef _WIN32
    char value[2]{};
    return ::cw::server::production_publish::win32_option_a(::GetEnvironmentVariableA, name, value, 2) == 1 && value[0] == '1';
#else
    const char* v = ::cw::server::production_publish::option(name);
    return v && std::strcmp(v, "1") == 0;
#endif
}
inline bool enabled() noexcept { static const bool on = flag("CW_PLAN_RESIDENT_PROFILE"); return on; }
inline bool outer_serial() noexcept { static const bool on = flag("CW_PLAN_OUTER_SERIAL"); return on; }
inline bool inner_serial() noexcept { static const bool on = flag("CW_PLAN_INNER_SERIAL"); return on; }
struct sample { std::uint64_t user=0, kernel=0, cycles=0; bool cpu=false, cycle=false, fault=false; std::uint64_t faults=0; };
inline sample read() noexcept {
    sample s;
#ifdef _WIN32
    FILETIME c{},e{},k{},u{};
    if (GetThreadTimes(GetCurrentThread(), &c,&e,&k,&u)) {
        auto ns=[](FILETIME x) {return (std::uint64_t(x.dwHighDateTime)<<32 | x.dwLowDateTime)*100;};
        s.user=ns(u); s.kernel=ns(k); s.cpu=true;
    }
    // Process-wide fault counter; overlapping lane intervals must not be summed.
    using memory_fn=BOOL (WINAPI*)(HANDLE, PPROCESS_MEMORY_COUNTERS, DWORD);
    static auto mem=reinterpret_cast<memory_fn>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"),"K32GetProcessMemoryInfo"));
    PROCESS_MEMORY_COUNTERS mc{}; mc.cb=sizeof(mc);
    if(mem && mem(GetCurrentProcess(), &mc, sizeof(mc))) {s.faults=mc.PageFaultCount;s.fault=true;}
    ULONG64 cycles=0; if(QueryThreadCycleTime(GetCurrentThread(),&cycles)) {s.cycles=cycles; s.cycle=true;}
#else
    timespec t{}; if(clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t)==0) {s.user=std::uint64_t(t.tv_sec)*1000000000+std::uint64_t(t.tv_nsec);s.cpu=true;}
#endif
    return s;
}
struct scope {
    using clock=std::chrono::steady_clock;
    const char* name; bool active; clock::time_point start{}; sample first{};
    explicit scope(const char* n) noexcept : name(n),active(enabled()) {if(active){first=read();start=clock::now();}}
    scope(const scope&)=delete; scope& operator=(const scope&)=delete;
    void finish() noexcept {
        if(!active) return;
        active=false;
        auto end=clock::now(); auto last=read();
        auto elapsed=std::chrono::duration_cast<std::chrono::nanoseconds>(end-start).count();
        bool cpu=first.cpu&&last.cpu&&last.user>=first.user&&last.kernel>=first.kernel;
        bool cyc=first.cycle&&last.cycle&&last.cycles>=first.cycles;
        bool fault=first.fault&&last.fault&&last.faults>=first.faults;
        std::fprintf(stderr,"CW_PLAN_SCOPE\t%s\t%llu\t%llu\t%llu\t%llu\t%d\t%d\t%llu\t%d\n",name,
          static_cast<unsigned long long>(elapsed),static_cast<unsigned long long>(cpu?last.user-first.user:0),
          static_cast<unsigned long long>(cpu?last.kernel-first.kernel:0),static_cast<unsigned long long>(cyc?last.cycles-first.cycles:0),int(cpu),int(cyc),static_cast<unsigned long long>(fault?last.faults-first.faults:0),int(fault));
    }
    ~scope(){finish();}
};
template<class F> decltype(auto) measured(const char* name,F&& f) {scope timer(name);return f();}
inline void lanes(const char* which,std::size_t n) noexcept {if(enabled())std::fprintf(stderr,"CW_PLAN_LANES\t%s\t%llu\n",which,static_cast<unsigned long long>(n));}
}
