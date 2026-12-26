#include "win32.hpp"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <locale.h>
#include <strings.h>
#include <unistd.h>

namespace sotr::host {
int& crtErrno() {
    thread_local int value;
    return value;
}

namespace crt {
namespace {
// Microsoft's numbers, where they differ from Linux' or matter here.
enum { msRange = 34, msInvalid = 22, msTruncate = 80 };
int32_t fail(int error) { return crtErrno() = error; }

// ---- Start and end
using Function = void MSABI (*)();
using Checked = int32_t MSABI (*)();
struct ExitTable {
    Function *first, *last, *end;
};
MSABI void _initterm(const Function* from, const Function* to) {
    for (; from != to; ++from)
        if (*from) (*from)();
}
MSABI int32_t _initterm_e(const Checked* from, const Checked* to) {
    for (; from != to; ++from)
        if (auto error = *from ? (*from)() : 0) return error;
    return 0;
}
MSABI int32_t _initialize_onexit_table(ExitTable* table) {
    if (table) *table = {};
    return table ? 0 : -1;
}
MSABI int32_t _register_onexit_function(ExitTable* table, Function function) {
    if (table->last == table->end) {
        const size_t count = table->last - table->first, space = count ? count * 2 : 32;
        auto grown = static_cast<Function*>(std::realloc(table->first, space * sizeof(Function)));
        if (!grown) return -1;
        *table = {grown, grown + count, grown + space};
    }
    *table->last++ = function;
    return 0;
}
MSABI int32_t _execute_onexit_table(ExitTable* table) {
    while (table->last != table->first)
        if (auto function = *--table->last) function();
    std::free(table->first);
    *table = {};
    return 0;
}
// DLLs stay loaded until the process is gone, so what they want done at its end never runs.
MSABI int32_t _crt_atexit(Function) { return 0; }
MSABI int32_t _crt_at_quick_exit(Function) { return 0; }
MSABI void _cexit() {}
MSABI int32_t _configure_narrow_argv(int32_t) { return 0; }
MSABI int32_t _initialize_narrow_environment() { return 0; }
MSABI int32_t _seh_filter_dll(uint32_t, void*) { return 0; } // Keep looking for a handler.
MSABI int32_t* _errno() { return &crtErrno(); }
MSABI void _invalid_parameter_noinfo() { crtErrno() = msInvalid; }
MSABI void _invalid_parameter_noinfo_noreturn() { escape("a DLL passed an invalid parameter to its C runtime"); }
MSABI void abort() { escape("a DLL called abort"); }
MSABI void terminate() { escape("a DLL called terminate"); }

// ---- Memory
MSABI void* malloc(size_t size) { return std::malloc(size); }
MSABI void* calloc(size_t count, size_t size) { return std::calloc(count, size); }
MSABI void* realloc(void* memory, size_t size) { return std::realloc(memory, size); }
MSABI void free(void* memory) { std::free(memory); }
MSABI int32_t _callnewh(size_t) { return 0; } // No handler, so `new` throws.
MSABI void* memcpy(void* to, const void* from, size_t size) { return std::memcpy(to, from, size); }
MSABI void* memmove(void* to, const void* from, size_t size) { return std::memmove(to, from, size); }
MSABI void* memset(void* to, int32_t value, size_t size) { return std::memset(to, value, size); }
MSABI int32_t memcmp(const void* a, const void* b, size_t size) { return std::memcmp(a, b, size); }
MSABI const void* memchr(const void* text, int32_t c, size_t size) { return std::memchr(text, c, size); }

// ---- Text
MSABI const char* strchr(const char* text, int32_t c) { return std::strchr(text, c); }
MSABI int32_t strncmp(const char* a, const char* b, size_t size) { return std::strncmp(a, b, size); }
MSABI int32_t _stricmp(const char* a, const char* b) { return strcasecmp(a, b); }
MSABI const char16_t* wcschr(const char16_t* text, char16_t c) {
    for (;; ++text) {
        if (*text == c) return text;
        if (!*text) return nullptr;
    }
}
MSABI const char16_t* wcsrchr(const char16_t* text, char16_t c) {
    const char16_t* found = nullptr;
    for (;; ++text) {
        if (*text == c) found = text;
        if (!*text) return found;
    }
}
MSABI const char16_t* wcsstr(const char16_t* text, const char16_t* part) {
    const auto at = std::u16string_view(text).find(part);
    return at == std::u16string_view::npos ? nullptr : text + at;
}
// The checked copies empty the target when the source does not fit.
template <class Char> int32_t copy(Char* to, size_t space, size_t offset, std::basic_string_view<Char> from) {
    if (from.size() >= space - offset) {
        *to = 0;
        return fail(msRange);
    }
    std::copy(from.begin(), from.end(), to + offset);
    to[offset + from.size()] = 0;
    return 0;
}
MSABI int32_t strcpy_s(char* to, size_t space, const char* from) {
    if (!to || !space) return fail(msInvalid);
    if (!from) return *to = 0, fail(msInvalid);
    return copy<char>(to, space, 0, from);
}
MSABI int32_t strcat_s(char* to, size_t space, const char* from) {
    if (!to || !space) return fail(msInvalid);
    const size_t length = strnlen(to, space);
    if (!from || length == space) return *to = 0, fail(msInvalid);
    return copy<char>(to, space, length, from);
}
MSABI int32_t _splitpath_s(const char* path, char* drive, size_t driveSpace, char* directory, size_t directorySpace, char* name, size_t nameSpace,
                           char* extension, size_t extensionSpace) {
    if (!path) return fail(msInvalid);
    std::string_view rest = path;
    auto take = [&](size_t length) { // The first characters of what is left.
        auto part = rest.substr(0, length);
        rest.remove_prefix(part.size());
        return part;
    };
    const auto first = take(rest.size() > 1 && rest[1] == ':' ? 2 : 0), second = take(rest.find_last_of("\\/") + 1);
    const auto third = take(rest.rfind('.'));
    int32_t result = 0;
    auto give = [&](char* to, size_t space, std::string_view part) { // Every part is optional.
        if (to && space && copy<char>(to, space, 0, part)) result = msRange;
    };
    give(drive, driveSpace, first), give(directory, directorySpace, second);
    give(name, nameSpace, third), give(extension, extensionSpace, rest);
    return result;
}
MSABI int32_t wcscpy_s(char16_t* to, size_t space, const char16_t* from) {
    if (!to || !space) return fail(msInvalid);
    if (!from) return *to = 0, fail(msInvalid);
    return copy<char16_t>(to, space, 0, from);
}
MSABI int32_t wcsncpy_s(char16_t* to, size_t space, const char16_t* from, size_t count) {
    if (!to && !space && !count) return 0;
    if (!to || !space) return fail(msInvalid);
    if (!from) return *to = 0, count ? fail(msInvalid) : 0;
    size_t length = 0;
    while (length < count && from[length]) ++length;
    if (count == size_t(-1) && length >= space) { // _TRUNCATE
        copy<char16_t>(to, space, 0, {from, space - 1});
        return msTruncate;
    }
    return copy<char16_t>(to, space, 0, {from, length});
}

// ---- Numbers. A Windows long has 32 bits.
int32_t clampLong(long value) {
    if (value >= INT_MIN && value <= INT_MAX) return int32_t(value);
    crtErrno() = msRange;
    return value < 0 ? INT_MIN : INT_MAX;
}
MSABI double atof(const char* text) {
    static const locale_t plain = newlocale(LC_ALL_MASK, "C", nullptr); // Not the game's, which may want a decimal comma.
    return strtod_l(text, nullptr, plain);
}
MSABI int32_t atoi(const char* text) { return clampLong(std::strtol(text, nullptr, 10)); }
MSABI int32_t strtol(const char* text, char** end, int32_t base) { return clampLong(std::strtol(text, end, base)); }
MSABI int32_t wcstol(const char16_t* text, const char16_t** end, int32_t base) {
    std::string plain; // One byte per character, so that the end is at the same index.
    for (auto c = text; *c && *c < 0x80; ++c) plain += char(*c);
    char* stop;
    const auto value = std::strtol(plain.c_str(), &stop, base);
    if (end) *end = text + (stop - plain.c_str());
    return clampLong(value);
}

template <class T> int16_t classOf(T value) {
    switch (std::fpclassify(value)) {
    case FP_INFINITE: return 1;
    case FP_NAN: return 2;
    case FP_NORMAL: return -1;
    case FP_SUBNORMAL: return -2;
    default: return 0;
    }
}
MSABI int16_t _fdclass(float value) { return classOf(value); }
MSABI int16_t _dclass(double value) { return classOf(value); }
MSABI int16_t _ldclass(double value) { return classOf(value); } // A Windows long double is a double.
MSABI int32_t _dsign(double value) { return std::signbit(value) ? 0x8000 : 0; }
MSABI float ceilf(float value) { return std::ceil(value); }
MSABI float roundf(float value) { return std::round(value); }
MSABI float powf(float base, float exponent) { return std::pow(base, exponent); }
MSABI float tanf(float value) { return std::tan(value); }
MSABI double sqrt(double value) { return std::sqrt(value); }

// ---- Environment and locale
MSABI const char* getenv(const char* name) { return std::getenv(name); }
MSABI int32_t _dupenv_s(char** out, size_t* size, const char* name) {
    if (!out || !name) return fail(msInvalid);
    auto value = std::getenv(name);
    *out = value ? strdup(value) : nullptr;
    if (size) *size = value ? std::strlen(value) + 1 : 0;
    return 0;
}
MSABI int32_t _wgetenv_s(size_t* needed, char16_t* out, size_t space, const char16_t* name) {
    if (!needed || !name || (!out && space)) return fail(msInvalid);
    if (space) *out = 0;
    auto value = std::getenv(narrow(name).c_str());
    const auto wide = widen(value ? value : "");
    *needed = value ? wide.size() + 1 : 0;
    return !value || !space ? 0 : copy<char16_t>(out, space, 0, wide);
}
MSABI uint32_t ___lc_codepage_func() { return 0; } // The "C" locale.
// Microsoft's struct lconv. In the "C" locale only the decimal point is not empty.
struct Conventions {
    const char* text[10];
    char numbers[8];
    const char16_t* wide[8];
};
MSABI const Conventions* localeconv() {
    static constexpr Conventions plain{{".", "", "", "", "", "", "", "", "", ""},
                                       {CHAR_MAX, CHAR_MAX, CHAR_MAX, CHAR_MAX, CHAR_MAX, CHAR_MAX, CHAR_MAX, CHAR_MAX},
                                       {u".", u"", u"", u"", u"", u"", u"", u""}};
    return &plain;
}
MSABI int32_t _waccess(const char16_t* path, int32_t mode) {
    if (!path) return fail(msInvalid), -1;
    if (!access(linuxPath(narrow(path)).c_str(), mode & 6)) return 0; // 2 and 4 mean the same on Linux.
    crtErrno() = crtError(errno);
    return -1;
}

const Export table[] = {
    ENTRY(___lc_codepage_func), ENTRY(_callnewh), ENTRY(_cexit), ENTRY(_configure_narrow_argv),
    ENTRY(_crt_at_quick_exit), ENTRY(_crt_atexit), ENTRY(_dclass), ENTRY(_dsign), ENTRY(_dupenv_s), ENTRY(_errno),
    ENTRY(_execute_onexit_table), ENTRY(_fdclass), ENTRY(_initialize_narrow_environment), ENTRY(_initialize_onexit_table),
    ENTRY(_initterm), ENTRY(_initterm_e), ENTRY(_invalid_parameter_noinfo), ENTRY(_invalid_parameter_noinfo_noreturn),
    ENTRY(_ldclass), ENTRY(_register_onexit_function), ENTRY(_seh_filter_dll), ENTRY(_splitpath_s), ENTRY(_stricmp), ENTRY(_waccess),
    ENTRY(_wgetenv_s), ENTRY(abort), ENTRY(atof), ENTRY(atoi), ENTRY(calloc), ENTRY(ceilf), ENTRY(free), ENTRY(getenv), ENTRY(localeconv),
    ENTRY(malloc), ENTRY(memchr), ENTRY(memcmp), ENTRY(memcpy), ENTRY(memmove), ENTRY(memset), ENTRY(powf), ENTRY(realloc),
    ENTRY(roundf), ENTRY(sqrt), ENTRY(strcat_s), ENTRY(strchr), ENTRY(strcpy_s), ENTRY(strncmp), ENTRY(strtol), ENTRY(tanf),
    ENTRY(terminate), ENTRY(wcschr), ENTRY(wcscpy_s), ENTRY(wcsncpy_s), ENTRY(wcsrchr), ENTRY(wcsstr), ENTRY(wcstol),
};
} // namespace
} // namespace crt
std::span<const Export> crtExports() { return crt::table; }
} // namespace sotr::host
