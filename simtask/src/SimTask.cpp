/* SimTask executable entry point. No user-defined main() is required. */
#include <SimTask.hpp>
#include "../../server_engine/project/task/runtime/task_host.hpp"
#include "../../server_engine/project/task/runtime/task_variables.hpp"

#include <Windows.h>
#include <charconv>
#include <cstring>
#include <string>
#include <mutex>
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

class shared_object_index {
    using group_key = std::pair<std::string_view, std::string_view>;
    using group_entry = cw::server::task_runtime::task_object_index_group;
    using object_entry = cw::server::task_runtime::task_object_catalog_entry;

    std::string_view strings_;
    const std::byte* slots_ = nullptr;
    const std::byte* groups_ = nullptr;
    const std::byte* offsets_ = nullptr;
    const std::byte* objects_ = nullptr;
    std::size_t slot_count_ = 0;
    std::size_t group_count_ = 0;
    std::size_t object_count_ = 0;
    std::uint64_t offset_count_ = 0;
    std::mutex cache_mutex_;
    std::unordered_map<std::size_t, std::vector<void*>> cache_;

    std::string_view text(std::uint32_t start, std::uint32_t length) const noexcept {
        if (start > strings_.size() || length > strings_.size() - start) return {};
        return strings_.substr(start, length);
    }

    group_entry group_at(std::size_t index) const noexcept {
        return read_catalog<group_entry>(groups_ + index * sizeof(group_entry));
    }

    group_key key(group_entry group) const noexcept {
        return {text(group.type_offset, group.type_size), text(group.view_offset, group.view_size)};
    }

    std::size_t locate_group(const group_key& target, group_entry& group) const noexcept {
        std::size_t first = 0;
        std::size_t last = group_count_;
        while (first < last) {
            const auto middle = first + (last - first) / 2;
            if (key(group_at(middle)) < target) first = middle + 1;
            else last = middle;
        }
        if (first == group_count_) return group_count_;
        group = group_at(first);
        const auto mapped_key = key(group);
        if (mapped_key != target || group.begin > offset_count_ ||
            group.count > offset_count_ - group.begin) return group_count_;
        return first;
    }

    static constexpr group_key typed_blocks{"U_BLOCK", "@typed"};

    static void* address(std::uint64_t offset) noexcept {
        return offset < SimTask::SharedMemorySize()
            ? static_cast<std::byte*>(SimTask::SharedMemory()) + offset : nullptr;
    }

public:
    shared_object_index() noexcept {
        using namespace cw::server::task_runtime;
        const auto* bytes = loaded_catalog().bytes;
        MEMORY_BASIC_INFORMATION region{};
        if (!bytes || !VirtualQuery(bytes, &region, sizeof region) ||
            region.RegionSize < sizeof(variable_catalog_header)) return;
        const auto header = read_catalog<variable_catalog_header>(bytes);
        if (header.magic != variable_catalog_magic || header.size > region.RegionSize ||
            header.size < sizeof header + sizeof(task_object_catalog_footer) ||
            header.count > (header.size - sizeof header) / sizeof(variable_catalog_entry)) return;
        const auto end = header.size - sizeof(task_object_catalog_footer);
        const auto footer = read_catalog<task_object_catalog_footer>(bytes + end);
        const auto names = sizeof header + std::size_t{header.count} * sizeof(variable_catalog_entry);
        if (footer.magic != task_object_catalog_magic || footer.table_offset > end ||
            footer.table_offset < names + sizeof(std::uint64_t) ||
            end - footer.table_offset != std::uint64_t{footer.count} * sizeof(object_entry)) return;
        const auto locator = footer.table_offset - sizeof(std::uint64_t);
        const auto start = read_catalog<std::uint64_t>(bytes + locator);
        if (start < names || start > locator || locator - start < sizeof(task_object_index_header)) return;
        const auto index = read_catalog<task_object_index_header>(bytes + start);
        if (index.magic != task_object_index_magic || !index.slot_count ||
            (index.slot_count & (index.slot_count - 1))) return;
        const auto slot_bytes = std::uint64_t{index.slot_count} * sizeof(std::uint32_t);
        const auto group_bytes = std::uint64_t{index.group_count} * sizeof(group_entry);
        const auto fixed = sizeof index + slot_bytes + group_bytes;
        if (fixed > locator - start || (locator - start - fixed) % sizeof(std::uint64_t) ||
            index.offset_count != (locator - start - fixed) / sizeof(std::uint64_t)) return;

        strings_ = {reinterpret_cast<const char*>(bytes + names), static_cast<std::size_t>(start - names)};
        slots_ = bytes + start + sizeof index;
        groups_ = slots_ + slot_bytes;
        offsets_ = groups_ + group_bytes;
        objects_ = bytes + footer.table_offset;
        slot_count_ = index.slot_count;
        group_count_ = index.group_count;
        object_count_ = footer.count;
        offset_count_ = index.offset_count;
    }

    bool valid() const noexcept { return slots_ != nullptr; }

    void* find(std::string_view name) const noexcept {
        if (name.empty()) return nullptr;
        auto slot = cw::server::task_runtime::task_object_name_hash(name) & (slot_count_ - 1);
        for (std::size_t probe = 0; probe < slot_count_; ++probe) {
            const auto index = read_catalog<std::uint32_t>(slots_ + slot * sizeof(std::uint32_t));
            if (!index || index > object_count_) return nullptr;
            const auto entry = read_catalog<object_entry>(objects_ + (index - 1ull) * sizeof(object_entry));
            if (name == text(entry.name_offset, entry.name_size)) return address(entry.offset);
            slot = (slot + 1) & (slot_count_ - 1);
        }
        return nullptr;
    }

    std::size_t block_count() const noexcept {
        group_entry group;
        if (locate_group(typed_blocks, group) == group_count_ || group.count % 3) return 0;
        return static_cast<std::size_t>(group.count / 3);
    }

    bool visit_blocks(bool (*visitor)(SimTask::BlockInstance, void*), void* context) const {
        group_entry group;
        if (locate_group(typed_blocks, group) == group_count_ || group.count % 3) return false;
        auto* memory = static_cast<std::byte*>(SimTask::SharedMemory());
        const auto size = SimTask::SharedMemorySize();
        const auto* words = offsets_ + group.begin * sizeof(std::uint64_t);
        for (std::uint64_t i = 0; i < group.count; i += 3, words += 3 * sizeof(std::uint64_t)) {
            const auto instance = read_catalog<std::uint64_t>(words);
            const auto order = read_catalog<std::uint64_t>(words + sizeof(std::uint64_t));
            const auto id = read_catalog<std::uint64_t>(words + 2 * sizeof(std::uint64_t));
            if (instance >= size || order >= size || !visitor({memory + instance, memory + order, id}, context))
                return false;
        }
        return true;
    }

    std::span<void* const> find_group(std::string_view type, std::string_view base) {
        const group_key target{type, base};
        struct recent_group {
            group_key key;
            std::span<void* const> addresses;
        };
        // A task normally repeats its filters every cycle. Cache only mapped keys.
        static thread_local recent_group recent{};
        if (!recent.addresses.empty() && recent.key == target) return recent.addresses;

        group_entry group;
        const auto first = locate_group(target, group);
        if (first == group_count_) return {};
        const auto mapped_key = key(group);
        const std::lock_guard lock(cache_mutex_);
        const auto found = cache_.find(first);
        if (found != cache_.end()) {
            recent = {mapped_key, found->second};
            return recent.addresses;
        }

        std::vector<void*> addresses;
        addresses.reserve(static_cast<std::size_t>(group.count));
        for (std::uint64_t i = 0; i < group.count; ++i) {
            const auto offset = read_catalog<std::uint64_t>(offsets_ + (group.begin + i) * sizeof(std::uint64_t));
            auto* pointer = address(offset);
            if (!pointer) return {};
            addresses.push_back(pointer);
        }
        recent = {mapped_key, cache_.emplace(first, std::move(addresses)).first->second};
        return recent.addresses;
    }
};

shared_object_index& shared_index() noexcept {
    static shared_object_index index;
    return index;
}

class object_index {
    using address_groups = std::unordered_map<std::string_view, std::vector<void*>>;
public:
    std::unordered_map<std::string_view, void*> names;
    address_groups by_base;
    std::unordered_map<std::string_view, address_groups> by_type;
    std::vector<void*> all;
    bool valid = false;

    object_index() noexcept {
        try { valid = load(); } catch (...) {}
    }
private:
    bool load() {
        using namespace cw::server::task_runtime;
        const auto* bytes = loaded_catalog().bytes;
        MEMORY_BASIC_INFORMATION region{};
        if (!bytes || !VirtualQuery(bytes, &region, sizeof region) ||
            region.RegionSize < sizeof(variable_catalog_header)) return false;
        const auto& header = *reinterpret_cast<const variable_catalog_header*>(bytes);
        if (header.magic != variable_catalog_magic || header.size > region.RegionSize ||
            header.size < sizeof header + sizeof(task_object_catalog_footer) ||
            header.count > (header.size - sizeof header) / sizeof(variable_catalog_entry)) return false;

        task_object_catalog_footer footer;
        std::memcpy(&footer, bytes + header.size - sizeof footer, sizeof footer);
        const auto name_offset = sizeof header + std::size_t{header.count} * sizeof(variable_catalog_entry);
        if (footer.magic != task_object_catalog_magic || footer.table_offset < name_offset ||
            footer.table_offset > header.size - sizeof footer ||
            (header.size - sizeof footer - footer.table_offset) % sizeof(task_object_catalog_entry) ||
            footer.count != (header.size - sizeof footer - footer.table_offset) / sizeof(task_object_catalog_entry))
            return false;

        const std::string_view strings(reinterpret_cast<const char*>(bytes + name_offset),
            static_cast<std::size_t>(footer.table_offset) - name_offset);
        const auto text = [&](std::uint32_t offset, std::uint32_t size) {
            return offset <= strings.size() && size <= strings.size() - offset
                ? strings.substr(offset, size) : std::string_view{};
        };
        for (std::uint32_t i = 0; i < footer.count; ++i) {
            task_object_catalog_entry entry;
            std::memcpy(&entry, bytes + footer.table_offset + std::size_t{i} * sizeof(entry), sizeof(entry));
            const auto name = text(entry.name_offset, entry.name_size);
            const auto type = text(entry.type_offset, entry.type_size);
            const auto view = text(entry.view_offset, entry.view_size);
            if (name.empty() || entry.offset >= SimTask::SharedMemorySize()) return false;
            auto* address = static_cast<std::byte*>(SimTask::SharedMemory()) + entry.offset;
            if (entry.type_size == 0 && entry.view_size == 0) {
                names.try_emplace(name, address);
                continue;
            }
            if (type.empty() || view.empty()) return false;
            if (type == view) {
                names.try_emplace(name, address);
                all.push_back(address);
                by_type[type][{}].push_back(address);
            }
            by_base[view].push_back(address);
            by_type[type][view].push_back(address);
        }
        return true;
    }
};

const object_index& indexed_objects() noexcept {
    static const object_index index;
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

Variable getvar(std::string_view name) noexcept {
    using namespace cw::server::task_runtime;
    if (!SharedMemory()) return {};
    // Each host attaches once and exits after detaching.
    const auto& catalog = loaded_catalog();
    if (!catalog.bytes) return {};
    MEMORY_BASIC_INFORMATION region{};
    if (!VirtualQuery(catalog.bytes, &region, sizeof region) || region.RegionSize < sizeof(variable_catalog_header))
        return {};
    const auto& header = *reinterpret_cast<const variable_catalog_header*>(catalog.bytes);
    if (header.magic != variable_catalog_magic || header.size < sizeof header || header.size > region.RegionSize ||
        header.count > (header.size - sizeof header) / sizeof(variable_catalog_entry)) return {};
    const auto* entries = reinterpret_cast<const variable_catalog_entry*>(catalog.bytes + sizeof header);
    const auto names_offset = sizeof header + header.count * sizeof(variable_catalog_entry);
    const auto names_size = header.size - names_offset;
    const auto* names = reinterpret_cast<const char*>(catalog.bytes + names_offset);
    if (name.starts_with("::")) name.remove_prefix(2);
    for (std::uint32_t i = 0; i < header.count; ++i) {
        const auto& entry = entries[i];
        if (entry.name_offset > names_size || entry.name_size > names_size - entry.name_offset ||
            !entry.size || entry.offset > SharedMemorySize() || entry.size > SharedMemorySize() - entry.offset)
            return {};
        const std::string_view spelling(names + entry.name_offset, entry.name_size);
        auto bit = entry.bit;
        if (name != spelling) {
            if (!entry.bit_count || !name.starts_with(spelling) ||
                name.size() <= spelling.size() + 1 || name[spelling.size()] != '.') continue;
            const auto suffix = name.substr(spelling.size() + 1);
            unsigned value = 0;
            const auto parsed = std::from_chars(suffix.data(), suffix.data() + suffix.size(), value);
            if (parsed.ec != std::errc{} || parsed.ptr != suffix.data() + suffix.size() ||
                value >= entry.bit_count) continue;
            bit = static_cast<std::uint8_t>(value);
        }
        if (bit != no_bit && bit / 8 >= entry.size) return {};
        return {static_cast<std::byte*>(SharedMemory()) + entry.offset, entry.size, bit};
    }
    return {};
}
std::size_t block_count() noexcept {
    return SharedMemory() ? shared_index().block_count() : 0;
}

bool visit_blocks(bool (*visitor)(BlockInstance, void*), void* context) {
    return SharedMemory() && visitor && shared_index().visit_blocks(visitor, context);
}

void* object_address(std::string_view name) noexcept {
    if (!SharedMemory()) return nullptr;
    const auto& shared = shared_index();
    if (shared.valid()) return shared.find(without_root(name));
    const auto& index = indexed_objects();
    if (!index.valid) return nullptr;
    const auto found = index.names.find(without_root(name));
    return found == index.names.end() ? nullptr : found->second;
}

std::span<void* const> getvars(std::string_view type, std::string_view base_type) noexcept {
    if (!SharedMemory()) return {};
    type = without_root(type);
    base_type = without_root(base_type);
    auto& shared = shared_index();
    if (shared.valid()) {
        try { return shared.find_group(type, base_type); } catch (...) { return {}; }
    }
    const auto& index = indexed_objects();
    if (!index.valid) return {};
    if (type.empty()) {
        if (base_type.empty()) return index.all;
        const auto found = index.by_base.find(base_type);
        return found == index.by_base.end() ? std::span<void* const>{} : found->second;
    }
    const auto concrete = index.by_type.find(type);
    if (concrete == index.by_type.end()) return {};
    const auto view = concrete->second.find(base_type);
    return view == concrete->second.end() ? std::span<void* const>{} : view->second;
}

}
