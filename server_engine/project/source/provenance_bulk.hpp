#pragma once
// Typed staging expansion directly into the final vector tail, four records per SSE2 iteration.
#include <array>
#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>
#include <vector>
#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#endif
namespace cw::server::native_links01 {
// Caller supplies the validated link kind bits, and the slot is nonzero and bounded.
// SIMD only when the actual representation agrees with the typed factory.
template<class Record,class File,class Make>
void append_producer_block(std::span<const File> files,std::uint32_t first,
    std::vector<Record>& out,Make make,std::uint32_t kind_bits){
    if(files.size()<4){for(std::size_t i=0;i<files.size();++i)out.push_back(make(files[i],first+static_cast<std::uint32_t>(i)));return;}
    const auto old=out.size();
    out.resize(old+files.size());
    auto* block=out.data()+old;
    bool packed=false;
#if defined(_M_X64) || defined(__SSE2__)
    if constexpr(sizeof(File)==4 && sizeof(Record)==8 && std::is_trivially_copyable_v<File> && std::is_trivially_copyable_v<Record> && std::endian::native==std::endian::little){
        if(!files.empty()){
            const auto f=files.front();
            const auto sample=std::bit_cast<std::array<std::uint32_t,2>>(make(f,first));
            packed=std::bit_cast<std::uint32_t>(f)==f.value() && sample[0]==f.value() && sample[1]==(kind_bits|first);
        }
    }
#endif
    {
        const auto n=files.size();
        std::size_t j=0;
#if defined(_M_X64) || defined(__SSE2__)
        if constexpr(sizeof(File)==4 && sizeof(Record)==8 && std::is_trivially_copyable_v<File> && std::is_trivially_copyable_v<Record>){
            if(packed){
                for(;j+4<=n;j+=4){
                    __m128i f;std::memcpy(&f,files.data()+j,sizeof(f));
                    const auto slot=first+static_cast<std::uint32_t>(j);
                    const auto slots=_mm_set_epi32(std::bit_cast<std::int32_t>(kind_bits|(slot+3)),std::bit_cast<std::int32_t>(kind_bits|(slot+2)),std::bit_cast<std::int32_t>(kind_bits|(slot+1)),std::bit_cast<std::int32_t>(kind_bits|slot));
                    const auto a=_mm_unpacklo_epi32(f,slots),b=_mm_unpackhi_epi32(f,slots);
                    std::memcpy(static_cast<void*>(block+j),&a,sizeof(a));
                    std::memcpy(static_cast<void*>(block+j+2),&b,sizeof(b));
                }
            }
        }
#else
        (void)packed;(void)kind_bits;
#endif
        for(;j<n;++j)block[j]=make(files[j],first+static_cast<std::uint32_t>(j));

    }
}
}
