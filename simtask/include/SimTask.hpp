#pragma once

#include <atomic>
#include <array>
#include <type_traits>
#include <vector>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

/* User-defined entry points. SimTask.lib owns main() and the control protocol. */
inline constexpr int TASK_OK = 0;
inline constexpr int TASK_FAIL = 1;

namespace SimTask {
    void* SharedMemory() noexcept;
    std::size_t SharedMemorySize() noexcept;

    // Native scalar address; no special bit references.
    struct Variable final {
        void* address = nullptr;
        std::uint8_t size = 0;
        explicit operator bool() const noexcept { return address != nullptr; }
    };

    struct BlockInstance {
        void* address;
        void* order;
        std::uint64_t type_id;
    };

    constexpr std::uint64_t block_type_id(std::string_view key) noexcept {
        std::uint64_t hash = 14695981039346656037ull;
        for (unsigned char byte : key) hash = (hash ^ byte) * 1099511628211ull;
        return hash;
    }

    std::size_t block_count() noexcept;
    bool visit_blocks(bool (*visitor)(BlockInstance, void*), void* context);

    Variable getvar(std::string_view name) noexcept;
    void* object_address(std::string_view name) noexcept;
    std::span<void* const> getvars(std::string_view type, std::string_view base_type = {}) noexcept;
    namespace detail {
        // Compiler spelling is transport metadata, not an RTTI/process-local hash.
        template<class T> constexpr std::string_view raw_type_name() noexcept {
#if defined(_MSC_VER)
            constexpr std::string_view signature = __FUNCSIG__;
            constexpr auto marker = std::string_view{"raw_type_name<"};
            constexpr auto first = signature.find(marker);
            constexpr auto last = signature.rfind(">(void)");
            static_assert(first != std::string_view::npos && last != std::string_view::npos && last > first + marker.size());
            return signature.substr(first + marker.size(), last - first - marker.size());
#elif defined(__clang__)
            constexpr std::string_view signature = __PRETTY_FUNCTION__;
            constexpr auto first = signature.find("T = ") + 4;
            constexpr auto last = signature.rfind(']');
            return signature.substr(first, last-first);
#elif defined(__GNUC__)
            constexpr std::string_view signature = __PRETTY_FUNCTION__;
            constexpr auto first = signature.find("T = ") + 4;
            constexpr auto last = signature.find(';',first);
            return signature.substr(first,(last == std::string_view::npos ? signature.rfind(']') : last)-first);
#else
#error Unsupported compiler for SimTask typed API
#endif
        }
        constexpr bool punctuation(char c) noexcept {
            return c=='<' || c=='>' || c==',' || c=='[' || c==']' || c=='*' || c=='&' || c==':';
        }
        template<std::size_t N> struct normalized_name { std::array<char,N> bytes{}; std::size_t size=0; };
        template<class T> consteval auto normalized_type_name() {
            constexpr auto raw = raw_type_name<T>();
            normalized_name<raw.size()*2+32> out;
            auto append = [&](std::string_view text) { for(char c:text) out.bytes[out.size++]=c; };
            for(std::size_t i=0;i<raw.size();) {
                const bool boundary=i==0 || raw[i-1]==' ' || punctuation(raw[i-1]);
                if(boundary) {
                    bool skipped=false;
                    for(auto prefix:{std::string_view{"struct "},std::string_view{"class "},std::string_view{"union "},std::string_view{"enum "}}) {
                        if(raw.substr(i).starts_with(prefix)){i+=prefix.size();skipped=true;break;}
                    }
                    if(skipped)continue;
                    if(raw.substr(i).starts_with("__int64")){append("long long");i+=7;continue;}
                }
                if(raw[i]==' ') {
                    while(i<raw.size()&&raw[i]==' ')++i;
                    if(out.size && i<raw.size() && !punctuation(out.bytes[out.size-1]) && !punctuation(raw[i]))append(" ");
                    continue;
                }
                out.bytes[out.size++]=raw[i++];
            }
            return out;
        }
        template<class T> inline constexpr auto type_name_storage = normalized_type_name<T>();
        template<class T> constexpr std::string_view type_key() noexcept {
            return {type_name_storage<T>.bytes.data(),type_name_storage<T>.size};
        }
        // concrete empty means all objects exposing the requested view type.
        std::vector<void*> typed_group(std::string_view concrete, std::string_view view,
            std::size_t concrete_size, std::size_t view_size);
    }

    template<class T> constexpr std::uint64_t type_id() noexcept {
        return block_type_id(detail::type_key<T>());
    }

    // One argument selects every matching view (including derived instances).
    // Two arguments select one concrete type and return its Base subobjects.
    // Typed pointer arrays are real T* arrays; never reinterpret void** as T**.
    template<class T, class Base = void>
    std::span<std::conditional_t<std::is_void_v<Base>,T,Base>* const> getvars() noexcept {
        using View = std::conditional_t<std::is_void_v<Base>,T,Base>;
        static_assert(!std::is_const_v<T> && !std::is_volatile_v<T> && !std::is_reference_v<T> && !std::is_array_v<T> && !std::is_pointer_v<T>);
        static_assert(!std::is_const_v<View> && !std::is_volatile_v<View> && !std::is_reference_v<View> && !std::is_array_v<View> && !std::is_pointer_v<View>);
        static_assert(std::is_void_v<Base> || std::is_same_v<T,View> || std::is_base_of_v<View,T>);
        if(!SharedMemory()) return {};
        try {
            // Task host attaches once and exits before Project SHM is destroyed.
            static const std::vector<View*> cache = [] {
                const auto addresses = detail::typed_group(
                    std::is_void_v<Base> ? std::string_view{} : detail::type_key<T>(),
                    detail::type_key<View>(), std::is_void_v<Base> ? 0 : sizeof(T), sizeof(View));
                std::vector<View*> result; result.reserve(addresses.size());
                for(auto* address:addresses) result.push_back(static_cast<View*>(address));
                return result;
            }();
            return cache;
        } catch(...) { return {}; }
    }
}

void TASKINIT();
int TASKMAIN();
void TASKDONE();
