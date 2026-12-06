#pragma once
// Mandatory published envelope, no changes to section offsets or WHO/WHERE.
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <random>
#include <span>

namespace cw::server::artifact_generation {
struct identifier {
    std::uint64_t low=0,high=0;
    constexpr bool valid() const noexcept {return low!=0 || high!=0;}
    friend constexpr bool operator==(identifier,identifier) noexcept=default;
};
enum class state {invalid,unsealed,stamped};
struct parsed {state status=state::invalid;identifier id{};};
inline constexpr std::size_t compiled_flag=28, compiled_stamp=96, compiled_tail=128, compiled_crc=248;
inline constexpr std::size_t runtime_stamp=32, stamp_bytes=32;
inline constexpr std::uint32_t feature=1;
inline constexpr std::uint32_t catalog_schema=3; // Bump for producer/key semantics changes.
static_assert(std::endian::native==std::endian::little);
template<class T> inline T read(std::span<const std::byte> b,std::size_t at) noexcept {
    T v{};std::memcpy(&v,b.data()+at,sizeof v);return v;
}
template<class T> inline void write(std::span<std::byte> b,std::size_t at,T v) noexcept {std::memcpy(b.data()+at,&v,sizeof v);}
inline bool zero(std::span<const std::byte> b) noexcept {return std::all_of(b.begin(),b.end(),[](auto v){return v==std::byte{};});}
inline parsed decode_stamp(std::span<const std::byte> b) noexcept {
    if(b.size()!=stamp_bytes)return {};
    if(zero(b))return {state::unsealed,{}};
    identifier id{read<std::uint64_t>(b,0),read<std::uint64_t>(b,8)};
    if(!id.valid()||read<std::uint64_t>(b,16)!=~id.low||read<std::uint64_t>(b,24)!=~id.high)return {};
    return {state::stamped,id};
}
// Structural bind also sees temporary unsealed images during encoding.
// Only matches() admits a pair to resident creation.
// Existing compiled header CRC covers the feature bit and stamp.
inline parsed compiled(std::span<const std::byte> b) noexcept {
    if(b.size()<256||!zero(b.subspan(compiled_tail,240-compiled_tail)))return {};
    const auto f=read<std::uint32_t>(b,compiled_flag);
    const auto s=decode_stamp(b.subspan(compiled_stamp,stamp_bytes));
    if((f==0&&s.status==state::unsealed)||(f==feature&&s.status==state::stamped))return s;
    return {};
}
inline parsed runtime(std::span<const std::byte> b) noexcept {
    if(b.size()<64)return {};
    return decode_stamp(b.subspan(runtime_stamp,stamp_bytes));
}
inline bool matches(parsed c,parsed r) noexcept {
    return c.status==state::stamped&&r.status==state::stamped&&c.id.valid()&&c.id==r.id;
}
inline void encode_stamp(std::span<std::byte> b,identifier id) noexcept {
    write(b,0,id.low);write(b,8,id.high);write(b,16,~id.low);write(b,24,~id.high);
}
// Caller must refresh compiled header CRC before exposing the image.
inline bool stamp_compiled(std::span<std::byte> b,identifier id) noexcept {
    if(!id.valid()||compiled(b).status!=state::unsealed)return false;
    encode_stamp(b.subspan(compiled_stamp,stamp_bytes),id);write(b,compiled_flag,feature);return true;
}
// The runtime stamp is written ONLY after all physical columns were encoded.
inline bool stamp_runtime(std::span<std::byte> b,identifier id) noexcept {
    if(!id.valid()||runtime(b).status!=state::unsealed)return false;
    encode_stamp(b.subspan(runtime_stamp,stamp_bytes),id);return true;
}
inline identifier generate() noexcept {
    try {
        std::random_device entropy;
        std::uniform_int_distribution<std::uint64_t> random;
        identifier id{random(entropy),random(entropy)};
        return id.valid()?id:identifier{};
    } catch(...) {return {};}
}
// New cache schema: explicit equality, not a cryptographic digest of inputs.
// Runtime address and mapped size remain part of the identity. Schema is the
// producer epoch; schema-2 entries are rejected and rebuilt.
inline std::array<std::byte,32> catalog_key(identifier id,std::uint64_t base,std::uint64_t bytes) noexcept {
    std::array<std::byte,32> out{};
    write(out,0,id.low);write(out,8,id.high);write(out,16,base);write(out,24,bytes);return out;
}
}
