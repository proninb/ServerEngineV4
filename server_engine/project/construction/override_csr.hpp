#pragma once
#include <cstdint>
#include <cstddef>
#include <vector>
#include <span>
#include <limits>
#include <stdexcept>
namespace cw::server::override_csr {
// Object indices are zero based. Raw endpoint 0 is a valid direct member.
struct seed { std::uint32_t object, target; };
enum class decision { fresh, source, prior };
class target_index {
    std::vector<std::uint32_t> offsets, targets;
    std::vector<std::uint64_t> direct, paths;
    std::uint64_t generation = 0;
    std::uint64_t& stamp(std::uint32_t raw, std::size_t member_limit, std::size_t path_limit) {
        const auto kind = raw & 0xc0000000u;
        const auto index = raw & 0x3fffffffu;
        if ((kind != 0 && kind != 0x40000000u) ||
            (kind == 0 ? index >= member_limit : index == 0 || index > path_limit))
            throw std::invalid_argument("invalid CSR endpoint");
        auto& table = kind == 0 ? direct : paths;
        if (index >= table.size()) table.resize(std::size_t(index)+1);
        return table[index];
    }
public:
    void build(std::size_t objects, const std::vector<seed>& seeds) {
        if (objects >= UINT32_MAX || seeds.size() >= UINT32_MAX) throw std::length_error("CSR limits");
        offsets.assign(objects+1,0); targets.resize(seeds.size());
        for (auto s:seeds) { if(s.object>=objects) throw std::invalid_argument("CSR object"); ++offsets[s.object+1]; }
        for(std::size_t i=1;i<offsets.size();++i) offsets[i]+=offsets[i-1];
        auto cursor=offsets;
        for(auto s:seeds) targets[cursor[s.object]++]=s.target;
    }
    void begin(std::size_t object, std::size_t member_limit, std::size_t path_limit) {
        if(object+1>=offsets.size() || 2*(std::uint64_t(object)+1)<=generation) throw std::invalid_argument("CSR object order");
        generation=2*(std::uint64_t(object)+1);
        for(auto i=offsets[object];i<offsets[object+1];++i) stamp(targets[i],member_limit,path_limit)=generation;
    }
    [[nodiscard]] std::span<const std::uint32_t> effective_seed_view(std::size_t object) const {
        if (object >= offsets.size() || offsets.size()-object < 2) throw std::invalid_argument("CSR object");
        return std::span<const std::uint32_t>{targets}.subspan(offsets[object], offsets[object+1]-offsets[object]);
    }
    [[nodiscard]] bool has_seeds(std::size_t object) const {
        if (object >= offsets.size() || offsets.size()-object < 2) throw std::invalid_argument("CSR object");
        return offsets[object] != offsets[object+1];
    }
    decision claim(std::uint32_t raw, std::size_t member_limit, std::size_t path_limit) {
        if (!generation) throw std::logic_error("CSR not started");
        auto& s=stamp(raw,member_limit,path_limit);
        if(s==generation) return decision::source;
        if(s==generation+1) return decision::prior;
        s=generation+1;
        return decision::fresh;
    }
    std::size_t bytes() const noexcept {return (offsets.capacity()+targets.capacity())*sizeof(std::uint32_t)+(direct.capacity()+paths.capacity())*sizeof(std::uint64_t);}
};
}
