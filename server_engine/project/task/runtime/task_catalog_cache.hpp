#include "../../publish_production_options.hpp"
#pragma once
// Windows Server-only optional derived cache. No Graph, ABI or VAR3 format change.
#include "task_catalog_cache_record.hpp"
#include "../../runtime/runtime_query.hpp"
#include "../../persistence/project_artifact.hpp"
#include "../../../read_only_file_mapping.hpp"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <vector>

namespace cw::server::task_runtime::catalog_cache {
class sha256 final {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    static void check(NTSTATUS status) { if(status < 0) throw std::runtime_error("catalog cache SHA-256"); }
public:
    sha256() {
        check(BCryptOpenAlgorithmProvider(&algorithm,BCRYPT_SHA256_ALGORITHM,nullptr,0));
        try { check(BCryptCreateHash(algorithm,&hash,nullptr,0,nullptr,0,0)); }
        catch (...) { BCryptCloseAlgorithmProvider(algorithm,0); throw; }
    }
    ~sha256() { if(hash) BCryptDestroyHash(hash); if(algorithm) BCryptCloseAlgorithmProvider(algorithm,0); }
    sha256(const sha256&) = delete;
    sha256& operator=(const sha256&) = delete;
    void add(std::span<const std::byte> data) {
        while(!data.empty()) {
            const auto n = (std::min)(data.size(),std::size_t{64*1024*1024});
            check(BCryptHashData(hash,reinterpret_cast<PUCHAR>(const_cast<std::byte*>(data.data())),static_cast<ULONG>(n),0));
            data=data.subspan(n);
        }
    }
    void part(std::span<const std::byte> data) {
        const std::uint64_t size=data.size(); add(std::as_bytes(std::span{&size,1})); add(data);
    }
    digest finish() { digest result{}; check(BCryptFinishHash(hash,reinterpret_cast<PUCHAR>(result.data()),static_cast<ULONG>(result.size()),0)); return result; }
};
inline digest hash_bytes(std::span<const std::byte> bytes) { sha256 h; h.add(bytes); return h.finish(); }

inline digest key_for(const compiled_project_view& graph,const runtime_binding_index& bindings,
    std::span<const std::byte> runtime) {
    sha256 h;
    const std::uint64_t scalars[]{disk_magic,version,compact::magic,runtime.size(),
        reinterpret_cast<std::uintptr_t>(runtime.data()),sizeof(void*),sizeof(compact::shape),sizeof(compact::edge),sizeof(compact::root)};
    h.part(std::as_bytes(std::span{scalars}));
    // Include the actual producer's compilation stamp. Rebuilding its TU
    // invalidates old cache entries even when the wire format stays VAR3.
    const auto producer = task_catalog_producer_revision();
    h.part(std::as_bytes(std::span{producer.data(),producer.size()}));
    const auto visit=[&](std::span<const std::byte> bytes){h.part(bytes);};
    graph.visit_task_catalog_inputs(visit);
    bindings.visit_task_catalog_inputs(visit);
    return h.finish();
}

inline std::filesystem::path cache_path(const project_artifact_layout& layout) {
    if(layout.root.empty()) return {};
    const auto path=layout.root/"tasks.bin";
    // Never replace a configurable primary artifact even when its name aliases tasks.bin.
    for(const auto* other:{&layout.compiled,&layout.runtime,&layout.manifest,&layout.source_save,&layout.database}) {
        if(other->empty()) continue;
        std::error_code ec;
        const auto left=std::filesystem::weakly_canonical(path,ec); if(ec)return {};
        const auto right=std::filesystem::weakly_canonical(*other,ec); if(ec)return {};
        if(CompareStringOrdinal(left.c_str(),-1,right.c_str(),-1,TRUE)==CSTR_EQUAL)return {};
        if(std::filesystem::equivalent(path,*other,ec))return {};
    }
    return path;
}

inline bool write_atomic(const std::filesystem::path& path,const digest& key,std::span<const std::byte> bytes) {
    if(bytes.empty()||bytes.size()>max_payload)return false;
    record header; header.key=key; header.bytes=bytes.size(); header.payload_sha=hash_bytes(bytes);
    static std::atomic<std::uint64_t> counter{0};
    auto temporary=path;
    temporary += L".tmp."+std::to_wstring(GetCurrentProcessId())+L"."+std::to_wstring(GetTickCount64())+L"."+std::to_wstring(++counter);
    const auto file=CreateFileW(temporary.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(file==INVALID_HANDLE_VALUE)return false;
    struct guard { HANDLE file; const std::filesystem::path& path; ~guard(){if(file!=INVALID_HANDLE_VALUE)CloseHandle(file);DeleteFileW(path.c_str());} } cleanup{file,temporary};
    const auto write=[&](std::span<const std::byte> data) {
        while(!data.empty()) {
            const auto n=static_cast<DWORD>((std::min)(data.size(),std::size_t{64*1024*1024}));
            DWORD written=0;
            if(!WriteFile(file,data.data(),n,&written,nullptr)||written!=n)return false;
            data=data.subspan(n);
        }
        return true;
    };
    if(!write(std::as_bytes(std::span{&header,1}))||!write(bytes)||!FlushFileBuffers(file))return false;
    if(!CloseHandle(file))return false; cleanup.file=INVALID_HANDLE_VALUE;
    return MoveFileExW(temporary.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)!=0;
}

struct image {
    read_only_file_mapping mapping;
    std::vector<std::byte> built;
    std::span<const std::byte> cached;
    [[nodiscard]] std::span<const std::byte> bytes() const noexcept {return cached.empty()?std::span<const std::byte>(built):cached;}
};

// Cache errors are misses, not Project errors. Only a failure of the canonical
// producer is fatal. The cache mapping is transient; _vars owns its own copy.
inline bool prepare(const project_artifact_layout& layout,const compiled_project_view& graph,
    const runtime_binding_index& bindings,std::span<const std::byte> runtime,
    bool allow_read,image& output,bool audit=false) noexcept {
    using clock=std::chrono::steady_clock;
    const auto start=clock::now();
    const auto elapsed=[&](auto t){return std::chrono::duration<double,std::milli>(clock::now()-t).count();};
    const bool trace=audit || (::cw::server::production_publish::option("CW_TASK_CATALOG_CACHE_AUDIT")!=nullptr);
    output.cached={}; output.mapping.reset(); output.built.clear();
    std::filesystem::path path;
    digest key{};
    bool eligible=false;
    const char* reason="disabled";
    double key_ms=0, read_ms=0, build_ms=0, write_ms=0;
    const auto report=[&](const char* status){if(trace)std::fprintf(stderr,
        "TASK_CATALOG_CACHE status=%s reason=%s bytes=%zu key_ms=%.3f read_ms=%.3f build_ms=%.3f write_ms=%.3f total_ms=%.3f\n",
        status,reason,output.bytes().size(),key_ms,read_ms,build_ms,write_ms,elapsed(start));};
    try {
        const auto begin=clock::now();
        const char* disabled=::cw::server::production_publish::option("CW_TASK_CATALOG_CACHE_DISABLE");
        if(disabled&&std::string_view(disabled)=="1") reason="disabled";
        else if((path=cache_path(layout)).empty()) reason="cache_path";
        else { key=key_for(graph,bindings,runtime); eligible=true; reason=allow_read?"missing_or_invalid":"publish"; }
        key_ms=elapsed(begin);
        if(eligible&&allow_read) {
            const auto read_start=clock::now();
            if(output.mapping.open(path)==read_only_file_mapping_result::success) {
                output.cached=validate(output.mapping.bytes(),key,runtime,hash_bytes);
                if(!output.cached.empty()) {read_ms=elapsed(read_start);reason="valid";report("HIT");return true;}
                reason="invalid";
            } else reason="missing";
            output.mapping.reset();read_ms=elapsed(read_start);
        }
    } catch(...) { output.cached={};output.mapping.reset();eligible=false;reason="cache_error"; }
    const auto build_start=clock::now();
    if(!build_task_variable_catalog(graph,bindings,runtime,output.built,audit)){build_ms=elapsed(build_start);report("FAIL");return false;}
    build_ms=elapsed(build_start);
    if(!eligible){report("BYPASS");return true;}
    const auto write_start=clock::now();bool saved=false;
    try{saved=write_atomic(path,key,output.built);}catch(...){}
    write_ms=elapsed(write_start);report(saved?"BUILT":"UNSAVED");return true;
}
}
