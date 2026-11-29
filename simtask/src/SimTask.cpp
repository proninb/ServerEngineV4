/* SimTask executable entry point. No user-defined main() is required. */
#include <SimTask.hpp>
#include "../../server_engine/project/task/runtime/task_host.hpp"
#include "../../server_engine/project/task/runtime/task_variables.hpp"
#include "../../server_engine/project/task/runtime/task_compact_catalog.hpp"
#include <map>

#include <Windows.h>
#include <charconv>
#include <cstring>
#include <string>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace {
bool initialize() {
    TASKINIT();
    return true;
}
bool execute() {
    return TASKMAIN() == 0;
}
void finalize() {
    TASKDONE();
}

struct catalog_view {
    const std::byte* bytes = nullptr;

    explicit catalog_view(std::string_view mapping) noexcept {
        try { open(mapping); } catch (...) {}
    }
    catalog_view(const catalog_view&) = delete;
    catalog_view& operator=(const catalog_view&) = delete;
    ~catalog_view() { if (bytes) UnmapViewOfFile(bytes); }

    void open(std::string_view mapping) {
        using namespace cw::server::task_runtime;
        std::wstring name(mapping.begin(), mapping.end());
        name.append(variable_catalog_suffix.begin(), variable_catalog_suffix.end());
        const auto handle = OpenFileMappingW(FILE_MAP_READ, FALSE, name.c_str());
        if (!handle) return;
        bytes = static_cast<const std::byte*>(MapViewOfFile(handle, FILE_MAP_READ, 0, 0, 0));
        CloseHandle(handle);
    }
};
const catalog_view& loaded_catalog() noexcept {
    static const catalog_view catalog(cw::server::task_runtime::shared_memory_name());
    return catalog;
}

std::string_view without_root(std::string_view name) noexcept {
    if (name.starts_with("::")) name.remove_prefix(2);
    return name;
}

template<class T>
T read_catalog(const std::byte* bytes) noexcept {
    T result;
    std::memcpy(&result, bytes, sizeof result);
    return result;
}

// VAR3 uses root + shape metadata; group lists are materialized on demand.
class compact_object_index {
    using cc_view = cw::server::task_runtime::compact::view;
    using cc_block = cw::server::task_runtime::compact::block;
    using key_type = std::pair<std::string,std::string>;
    bool present_value = false;
    cc_view data;
    std::mutex mutex;
    std::map<key_type,std::vector<void*>> groups;
    std::once_flag blocks_once;
    std::vector<cc_block> block_list;
    bool blocks_valid = false;

    static void* pointer(std::uint64_t offset) noexcept {
        if(offset>=SimTask::SharedMemorySize())return nullptr;
        return static_cast<std::byte*>(SimTask::SharedMemory())+offset;
    }
    bool prepare_blocks() noexcept {
        try {
            std::call_once(blocks_once,[&]{blocks_valid=data.blocks(block_list);if(!blocks_valid)block_list.clear();});
            return blocks_valid;
        }catch(...){return false;}
    }
public:
    compact_object_index() noexcept {
        using namespace cw::server::task_runtime;
        const auto* bytes=loaded_catalog().bytes;
        MEMORY_BASIC_INFORMATION region{};
        if(!bytes||!VirtualQuery(bytes,&region,sizeof region)||region.RegionSize<sizeof(variable_catalog_header))return;
        const auto h=read_catalog<variable_catalog_header>(bytes);
        if(h.magic!=compact::magic)return;
        present_value=true;
        if(h.size>region.RegionSize||h.size<sizeof h||!SimTask::SharedMemory())return;
        data=cc_view({bytes,static_cast<std::size_t>(h.size)},
            {static_cast<const std::byte*>(SimTask::SharedMemory()),SimTask::SharedMemorySize()});
    }
    bool present()const noexcept{return present_value;}
    SimTask::Variable getvar(std::string_view name) const noexcept {
        cw::server::task_runtime::compact::variable v;
        if(!data.getvar(name,v))return {};
        return {pointer(v.offset),v.size};
    }
    void* address(std::string_view name)const noexcept {
        std::uint64_t offset=0;return data.address(name,offset)?pointer(offset):nullptr;
    }
    std::span<void* const> group(std::string_view concrete,std::string_view base) noexcept {
        if(!data.valid())return {};
        // The cache owns its key strings and address vectors until task exit.
        struct recent_group { const compact_object_index* owner=nullptr;std::string_view type,base;std::span<void* const> result; };
        static thread_local recent_group recent;
        if(recent.owner==this && recent.type==concrete && recent.base==base)return recent.result;
        try{
            const std::lock_guard lock(mutex);
            key_type key{std::string(concrete),std::string(base)};
            auto it=groups.find(key);
            if(it==groups.end()){
                std::vector<std::uint64_t> offsets;
                if(!data.group(concrete,base,offsets))return {};
                std::vector<void*> addresses;addresses.reserve(offsets.size());
                for(auto offset:offsets){auto* p=pointer(offset);if(!p)return {};addresses.push_back(p);}
                it=groups.emplace(std::move(key),std::move(addresses)).first;
            }
            recent={this,it->first.first,it->first.second,it->second};return recent.result;
        }catch(...){return {};}
    }
    bool typed(std::string_view concrete,std::string_view view_name,std::size_t concrete_size,
        std::size_t view_size,std::vector<void*>& addresses) {
        std::vector<std::uint64_t> offsets;
        if(!data.typed_group(concrete,view_name,concrete_size,view_size,offsets))return false;
        addresses.clear();addresses.reserve(offsets.size());
        for(auto offset:offsets){auto* p=pointer(offset);if(!p)return false;addresses.push_back(p);}
        return true;
    }
    std::size_t block_count() noexcept {return prepare_blocks()?block_list.size():0;}
    bool visit_blocks(bool(*visitor)(SimTask::BlockInstance,void*),void* context) {
        if(!visitor||!prepare_blocks())return false;
        for(const auto& b:block_list){auto* a=pointer(b.address);auto* o=pointer(b.order);if(!a||!o||!visitor({a,o,b.type_id},context))return false;}
        return true;
    }
};

compact_object_index& compact_index() noexcept {
    static compact_object_index index;
    return index;
}


}

int main() {
    return cw::server::task_runtime::run_host({
        &initialize, &execute, &finalize
    });
}

namespace SimTask {
void* SharedMemory() noexcept {
    return cw::server::task_runtime::shared_memory_data();
}
std::size_t SharedMemorySize() noexcept {
    return cw::server::task_runtime::shared_memory_size();
}

std::vector<void*> detail::typed_group(std::string_view concrete, std::string_view view,
    std::size_t concrete_size, std::size_t view_size) {
    std::vector<void*> result;
    auto& index = compact_index();
    if (!index.present() || !index.typed(concrete,view,concrete_size,view_size,result))
        throw std::runtime_error("VAR3 typed lookup unavailable");
    return result;
}

Variable getvar(std::string_view name) noexcept {
    return SharedMemory() ? compact_index().getvar(name) : Variable{};
}

std::size_t block_count() noexcept {
    if (!SharedMemory()) return 0;
    auto& compact = compact_index();
    return compact.block_count();
}

bool visit_blocks(bool (*visitor)(BlockInstance, void*), void* context) {
    if (!SharedMemory() || !visitor) return false;
    auto& compact = compact_index();
    return compact.visit_blocks(visitor, context);
}

void* object_address(std::string_view name) noexcept {
    if (!SharedMemory()) return nullptr;
    auto& compact = compact_index();
    return compact.address(name);
}

std::span<void* const> getvars(std::string_view type, std::string_view base_type) noexcept {
    if (!SharedMemory()) return {};
    type = without_root(type);
    base_type = without_root(base_type);
    auto& compact = compact_index();
    return compact.group(type, base_type);
}

}
