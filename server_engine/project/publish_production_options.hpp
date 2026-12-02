#pragma once
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <cstddef>
namespace cw::server::production_publish {
inline char* selected_option(const char* name) noexcept {
    if (!name) return nullptr;
    if (std::strcmp(name, "CW_BIND_LIFETIME_PROFILE") == 0) { static char value[] = "0"; return value; }
    if (std::strcmp(name, "CW_CTOR_CENSUS") == 0) { static char value[] = "0"; return value; }
    if (std::strcmp(name, "CW_CTOR_MEMBER") == 0) { static char value[] = "1"; return value; }
    if (std::strcmp(name, "CW_CTOR_PATH") == 0) { static char value[] = "0"; return value; }
    if (std::strcmp(name, "CW_CTOR_SINGLE") == 0) { static char value[] = "1"; return value; }
    if (std::strcmp(name, "CW_EXPERIMENT_SHARED_LINK_INDEX") == 0) { static char value[] = "1"; return value; }
    if (std::strcmp(name, "CW_HEADER_BIND_MEMO") == 0) { static char value[] = "0"; return value; }
    if (std::strcmp(name, "CW_HEADER_BIND_WORKERS") == 0) { static char value[] = "8"; return value; }
    if (std::strcmp(name, "CW_LINK_BATCH_CENSUS") == 0) { static char value[] = "0"; return value; }
    if (std::strcmp(name, "CW_LINK_BATCH_PATHS") == 0) { static char value[] = "1"; return value; }
    if (std::strcmp(name, "CW_LINK_BATCH_ROOTS") == 0) { static char value[] = "1"; return value; }
    if (std::strcmp(name, "CW_LINK_PARALLEL_2") == 0) { static char value[] = "0"; return value; }
    if (std::strcmp(name, "CW_LINK_PARALLEL_4") == 0) { static char value[] = "0"; return value; }
    if (std::strcmp(name, "CW_LINK_PARALLEL_8") == 0) { static char value[] = "1"; return value; }
    if (std::strcmp(name, "CW_PLAN_INNER_SERIAL") == 0) { static char value[] = "0"; return value; }
    if (std::strcmp(name, "CW_PLAN_OUTER_SERIAL") == 0) { static char value[] = "0"; return value; }
    if (std::strcmp(name, "CW_PLAN_RESIDENT_PROFILE") == 0) { static char value[] = "0"; return value; }
    if (std::strcmp(name, "CW_RUNTIME_SHM_AUDIT") == 0) { static char value[] = "0"; return value; }
    if (std::strcmp(name, "CW_SOURCE_REPLAY_BATCH") == 0) { static char value[] = "1"; return value; }
    if (std::strcmp(name, "CW_SOURCE_REPLAY_TRACE") == 0) { static char value[] = "0"; return value; }
    if (std::strcmp(name, "CW_TASK_CATALOG_CACHE_AUDIT") == 0) { static char value[] = "0"; return value; }
    if (std::strcmp(name, "CW_TASK_VARIABLE_CATALOG_AUDIT") == 0) { static char value[] = "0"; return value; }
    if (std::strcmp(name, "CW_TYPED_PATH_CACHE") == 0) { static char value[] = "1"; return value; }
    if (std::strcmp(name, "CW_TYPED_PATH_COUNTS") == 0) { static char value[] = "0"; return value; }
    if (std::strcmp(name, "CW_TYPED_RECORD_MEMO") == 0) { static char value[] = "0"; return value; }
    if (std::strcmp(name, "CW_VALIDATION_REUSE") == 0) { static char value[] = "1"; return value; }
    if (std::strcmp(name, "CW_VALIDATION_TOUCH") == 0) { static char value[] = "0"; return value; }
    if (std::strcmp(name, "CW_VALIDATION_WORKERS") == 0) { static char value[] = "4"; return value; }
    return nullptr;
}
inline char* option(const char* name) noexcept {
    if (auto* selected = selected_option(name)) return selected;
    return std::getenv(name);
}

#if defined(_WIN32) || defined(CW_PRODUCTION_OPTIONS_TEST_CRT)
// Secure CRT wrappers. Unknown names and invalid arguments use the original
// CRT, including its invalid-parameter handler. A successful dupenv result
// owns a malloc allocation, never a pointer into the static policy table.
inline int dupenv_option(char** buffer, std::size_t* count, const char* name) noexcept {
    if (!buffer || !name) return ::_dupenv_s(buffer, count, name);
    const auto* selected = selected_option(name);
    if (!selected) return ::_dupenv_s(buffer, count, name);
    *buffer = nullptr;
    if (count) *count = 0;
    const auto size = std::strlen(selected) + 1;
    auto* copy = static_cast<char*>(std::malloc(size));
    if (!copy) { errno = ENOMEM; return ENOMEM; }
    std::memcpy(copy, selected, size);
    *buffer = copy;
    if (count) *count = size;
    return 0;
}
inline int getenv_option_s(std::size_t* count, char* buffer, std::size_t capacity, const char* name) noexcept {
    if (!count || !name || (!buffer && capacity != 0) || (buffer && capacity == 0))
        return ::getenv_s(count, buffer, capacity, name);
    const auto* selected = selected_option(name);
    if (!selected) return ::getenv_s(count, buffer, capacity, name);
    const auto size = std::strlen(selected) + 1;
    *count = size;
    if (!buffer) return 0; // size query
    if (capacity < size) { buffer[0] = '\0'; errno = ERANGE; return ERANGE; }
    std::memcpy(buffer, selected, size);
    return 0;
}
#endif

// Win32 ANSI reader: pass the original API from the call site. This keeps
// Windows.h out of the shared policy and preserves the native fallback.
// Windows environment names are case-insensitive. Only ASCII policy names
// are selected; all other names are delegated unchanged.
inline const char* selected_win32_option(const char* name) noexcept {
    if (!name) return nullptr;
    if (auto* selected = selected_option(name)) return selected;
    char upper[128];
    std::size_t i = 0;
    for (; i < sizeof(upper) - 1 && name[i]; ++i) {
        const auto ch = name[i];
        upper[i] = ch >= 'a' && ch <= 'z' ? static_cast<char>(ch - 'a' + 'A') : ch;
    }
    if (name[i]) return nullptr;
    upper[i] = '\0';
    return selected_option(upper);
}
template<class Native, class Size>
inline auto win32_option_a(Native native, const char* name, char* buffer, Size capacity) noexcept
    -> decltype(native(name, buffer, capacity)) {
    using result_type = decltype(native(name, buffer, capacity));
    const auto size = static_cast<result_type>(capacity);
    const auto* selected = selected_win32_option(name);
    if (!selected || (!buffer && size != 0)) return native(name, buffer, size);
    const auto required = static_cast<result_type>(std::strlen(selected) + 1);
    if (size < required) return required; // includes NUL; buffer contents unspecified
    std::memcpy(buffer, selected, required);
    return required - 1; // successful copy excludes NUL
}

} // namespace cw::server::production_publish
