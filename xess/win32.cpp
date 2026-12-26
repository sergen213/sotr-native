#include "win32.hpp"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <linux/futex.h>
#include <mutex>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <unordered_map>

namespace sotr::host {
std::string narrow(std::u16string_view text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        uint32_t c = text[i];
        if (c >= 0xd800 && c < 0xe000) {
            if (c < 0xdc00 && i + 1 < text.size() && text[i + 1] >= 0xdc00 && text[i + 1] < 0xe000)
                c = 0x10000 + ((c - 0xd800) << 10) + (text[++i] - 0xdc00);
            else c = 0xfffd;
        }
        if (c < 0x80) out += char(c);
        else {
            const int more = c < 0x800 ? 1 : c < 0x10000 ? 2 : 3;
            out += char(0xff << (7 - more) | c >> 6 * more);
            for (int k = more; k--;) out += char(0x80 | (c >> 6 * k & 0x3f));
        }
    }
    return out;
}

std::u16string widen(std::string_view text) {
    std::u16string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        const uint8_t lead = text[i++];
        const int more = lead < 0x80 ? 0 : lead >= 0xc2 && lead < 0xe0 ? 1 : lead >= 0xe0 && lead < 0xf0 ? 2 : lead >= 0xf0 && lead < 0xf5 ? 3 : -1;
        uint32_t c = more <= 0 ? lead : lead & (0x3f >> more);
        int got = 0;
        for (; got < more && i < text.size() && (text[i] & 0xc0) == 0x80; ++got) c = c << 6 | (text[i++] & 0x3f);
        static constexpr uint32_t least[] = {0, 0x80, 0x800, 0x10000};
        if (more < 0 || got < more || c < least[more] || c > 0x10ffff || (c >= 0xd800 && c < 0xe000)) c = 0xfffd;
        if (c >= 0x10000) out += char16_t(0xd7c0 + (c >> 10)), out += char16_t(0xdc00 + (c & 0x3ff));
        else out += char16_t(c);
    }
    return out;
}

std::string windowsPath(std::string_view path) {
    std::string out(path);
    for (auto& c : out)
        if (c == '/') c = '\\';
    return out.starts_with('\\') ? "Z:" + out : out;
}

std::string linuxPath(std::string_view path) {
    if (path.starts_with("\\\\?\\")) path.remove_prefix(4);
    if (path.size() >= 2 && (path[0] | 32) == 'z' && path[1] == ':') path.remove_prefix(2);
    std::string out(path);
    for (auto& c : out)
        if (c == '\\') c = '/';
    return out;
}

namespace {
enum Error : uint32_t {
    errorTooManyFiles = 4,
    errorInvalidHandle = 6,
    errorNotEnoughMemory = 8,
    errorInvalidParameter = 87,
    errorInsufficientBuffer = 122,
    errorModuleNotFound = 126,
    errorProcedureNotFound = 127,
    errorInvalidAddress = 487,
    errorNoUnicodeTranslation = 1113,
};
template <class T> T failed(Error error, T result) {
    lastError() = error;
    return result;
}

// ---- Modules. A handle is the image's address, or one of these for what we stand in for.
struct SystemModule {
    const char* name;
    const char* sign; // The DLL exists when somebody provides this function.
};
constexpr SystemModule systemModules[] = {
    {"kernel32.dll", "GetLastError"},
    {"kernelbase.dll", "GetLastError"},
    {"ntdll.dll", "RtlCaptureContext"},
    {"advapi32.dll", "RegOpenKeyExA"},
    {"setupapi.dll", "SetupGetInfDriverStoreLocationW"},
    {"cfgmgr32.dll", "CM_Locate_DevNodeW"},
    {"shlwapi.dll", "PathRemoveFileSpecW"},
    {"user32.dll", "MonitorFromWindow"},
    {"ole32.dll", "StringFromGUID2"},
    {"ucrtbase.dll", "malloc"},
    {"vcruntime140.dll", "memcpy"},
    {"vcruntime140_1.dll", "__CxxFrameHandler4"},
    {"msvcp140.dll", "?_Xlength_error@std@@YAXPEBD@Z"},
    {"dxgi.dll", "CreateDXGIFactory1"},
    {"d3d12.dll", "D3D12SerializeVersionedRootSignature"},
    {"vulkan-1.dll", "vkGetInstanceProcAddr"},
};
constexpr SystemModule apiSet{"api-ms-win.dll", "GetLastError"}; // Every "api-ms-win-..." name.
alignas(4096) constexpr uint8_t program[4096]{}; // The handle of the game itself. Not a PE file, so nothing to read.

const SystemModule* systemModule(const void* handle) {
    for (auto& module : systemModules)
        if (&module == handle) return &module;
    return handle == &apiSet ? &apiSet : nullptr;
}

std::string fileName(std::string_view path) { // Lower case, with an extension.
    std::string name(path.substr(path.find_last_of("\\/:") + 1));
    for (auto& c : name)
        if (c >= 'A' && c <= 'Z') c += 32;
    if (name.ends_with('.')) name.pop_back();
    else if (name.find('.') == name.npos && !name.empty()) name += ".dll";
    return name;
}

void* moduleNamed(std::string_view path) {
    const auto name = fileName(path);
    for (auto module : modules())
        if (module->state != Module::failed && module->name == name) return module->image.base;
    if (name.starts_with("api-ms-win-")) return const_cast<SystemModule*>(&apiSet);
    for (auto& module : systemModules)
        if (name == module.name && standIn(module.sign)) return const_cast<SystemModule*>(&module);
    return nullptr;
}

void* loadLibrary(const std::string& path, uint32_t flags) {
    auto found = moduleNamed(path);
    if (!found) {
        std::string file;
        if (path.find_first_of("\\/") != path.npos) file = linuxPath(path);
        else if (!(flags & 0x800)) // LOAD_LIBRARY_SEARCH_SYSTEM32
            for (auto module : modules()) {
                file = module->path.substr(0, module->path.rfind('/') + 1) + fileName(path);
                if (!access(file.c_str(), R_OK)) break;
            }
        // Asking for a DLL that is not there is normal. Only load() of one that is may complain.
        if (file.empty() || access(file.c_str(), R_OK)) lastError() = errorModuleNotFound;
        else if (auto module = load(file.c_str())) found = module->image.base;
    }
    if (tracing()) std::fprintf(stderr, "[SOTR] XeSS: LoadLibrary(%s, %x) = %p\n", path.c_str(), flags, found);
    return found;
}

std::string modulePath(const void* handle) {
    if (!handle || handle == program) {
        char path[PATH_MAX];
        const auto length = readlink("/proc/self/exe", path, sizeof path);
        return length > 0 ? windowsPath({path, size_t(length)}) : "";
    }
    if (auto system = systemModule(handle)) return std::string("C:\\Windows\\System32\\") + system->name;
    auto module = moduleAt(uintptr_t(handle));
    return module ? windowsPath(module->path) : "";
}

template <class Char> uint32_t copyPath(const std::basic_string<Char>& path, Char* out, uint32_t size) {
    if (path.empty()) return failed(errorModuleNotFound, 0u);
    if (!size) return failed(errorInsufficientBuffer, 0u);
    const auto length = std::min<size_t>(path.size(), size - 1);
    std::memcpy(out, path.data(), length * sizeof(Char));
    out[length] = 0;
    return length == path.size() ? uint32_t(length) : failed(errorInsufficientBuffer, size);
}

MSABI void* LoadLibraryExA(const char* name, void*, uint32_t flags) { return name ? loadLibrary(name, flags) : failed(errorInvalidParameter, nullptr); }
MSABI void* LoadLibraryExW(const char16_t* name, void*, uint32_t flags) { return name ? loadLibrary(narrow(name), flags) : failed(errorInvalidParameter, nullptr); }
MSABI void* LoadLibraryA(const char* name) { return LoadLibraryExA(name, nullptr, 0); }
MSABI void* LoadLibraryW(const char16_t* name) { return LoadLibraryExW(name, nullptr, 0); }
MSABI int32_t FreeLibrary(void*) { return 1; } // Modules stay.
MSABI int32_t DisableThreadLibraryCalls(void* handle) {
    auto module = moduleAt(uintptr_t(handle));
    if (!module) return failed(errorInvalidHandle, 0);
    module->threadCalls = false;
    return 1;
}
MSABI void* GetModuleHandleA(const char* name) {
    if (!name) return const_cast<uint8_t*>(program);
    auto found = moduleNamed(name);
    return found ? found : failed(errorModuleNotFound, nullptr);
}
MSABI void* GetModuleHandleW(const char16_t* name) { return GetModuleHandleA(name ? narrow(name).c_str() : nullptr); }
MSABI int32_t GetModuleHandleExA(uint32_t flags, const char* name, void** out) {
    if (!out) return failed(errorInvalidParameter, 0);
    if (flags & 4) { // By address.
        auto module = moduleAt(uintptr_t(name));
        *out = module ? module->image.base : failed(errorModuleNotFound, nullptr);
    } else *out = GetModuleHandleA(name);
    return *out != nullptr;
}
MSABI int32_t GetModuleHandleExW(uint32_t flags, const char16_t* name, void** out) {
    if (flags & 4 || !name) return GetModuleHandleExA(flags, reinterpret_cast<const char*>(name), out);
    return GetModuleHandleExA(flags, narrow(name).c_str(), out);
}
MSABI uint32_t GetModuleFileNameA(void* handle, char* out, uint32_t size) { return copyPath(modulePath(handle), out, size); }
MSABI uint32_t GetModuleFileNameW(void* handle, char16_t* out, uint32_t size) { return copyPath(widen(modulePath(handle)), out, size); }
MSABI uint32_t K32GetModuleFileNameExW(void*, void* handle, char16_t* out, uint32_t size) { return GetModuleFileNameW(handle, out, size); }
MSABI int32_t K32EnumProcessModules(void*, void** out, uint32_t bytes, uint32_t* needed) {
    const auto all = modules();
    for (size_t i = 0; i <= all.size() && (i + 1) * sizeof(void*) <= bytes; ++i)
        out[i] = i ? all[i - 1]->image.base : const_cast<uint8_t*>(program);
    *needed = uint32_t((all.size() + 1) * sizeof(void*));
    return 1;
}
MSABI void* GetProcAddress(void* handle, const char* name) {
    void* found = nullptr;
    const bool ordinal = uintptr_t(name) < 0x10000;
    if (ordinal) {
    } else if (systemModule(handle)) found = standIn(name);
    else if (auto module = moduleAt(uintptr_t(handle))) found = symbol(module, name);
    if (tracing()) std::fprintf(stderr, "[SOTR] XeSS: GetProcAddress(%s, %s) = %p\n", modulePath(handle).c_str(), ordinal ? "(an ordinal)" : name, found);
    return found ? found : failed(errorProcedureNotFound, nullptr);
}

// ---- Process, thread and errors
MSABI uint32_t GetLastError() { return lastError(); }
MSABI void SetLastError(uint32_t error) { lastError() = error; }
MSABI void* GetCurrentProcess() { return reinterpret_cast<void*>(intptr_t(-1)); }
MSABI uint32_t GetCurrentProcessId() { return getpid(); }
MSABI uint32_t GetCurrentThreadId() { return gettid(); }
MSABI int32_t TerminateProcess(void*, uint32_t code) {
    escape(("a DLL wanted to end the process with code " + std::to_string(code)).c_str()); // It ends its own call instead.
}
MSABI int32_t IsDebuggerPresent() { return 0; }
MSABI void* SetUnhandledExceptionFilter(void*) { return nullptr; }
MSABI int32_t UnhandledExceptionFilter(void*) { return 1; } // The caller ends the process next.
MSABI int32_t IsProcessorFeaturePresent(uint32_t feature) {
    switch (feature) {
    case 3: case 6: case 8: case 10: case 13: case 14: case 17: return 1; // Every x86-64 CPU of the last 15 years.
    case 36: return !!__builtin_cpu_supports("ssse3");
    case 37: return !!__builtin_cpu_supports("sse4.1");
    case 38: return !!__builtin_cpu_supports("sse4.2");
    case 39: return !!__builtin_cpu_supports("avx");
    case 40: return !!__builtin_cpu_supports("avx2");
    case 41: return !!__builtin_cpu_supports("avx512f");
    default: return 0; // Among them 23, "fast fail": its interrupt would kill the game.
    }
}
MSABI void OutputDebugStringA(const char* text) {
    if (tracing()) std::fprintf(stderr, "[SOTR] XeSS: %s\n", text ? text : "");
}
MSABI void OutputDebugStringW(const char16_t* text) { OutputDebugStringA(narrow(text).c_str()); }
MSABI uint32_t FormatMessageA(uint32_t flags, const void*, uint32_t id, uint32_t, char* out, uint32_t size, void*) {
    char text[32];
    const auto length = uint32_t(std::snprintf(text, sizeof text, "Windows error %u", id));
    if (flags & 0x100) { // The buffer is a pointer to fill in.
        auto copy = strdup(text);
        std::memcpy(out, &copy, sizeof copy);
        return length;
    }
    if (size <= length) return failed(errorInsufficientBuffer, 0u);
    std::memcpy(out, text, length + 1);
    return length;
}
MSABI void GetStartupInfoW(void* info) {
    std::memset(info, 0, 104);
    *static_cast<uint32_t*>(info) = 104;
}
struct SystemInfo {
    uint16_t architecture, reserved;
    uint32_t pageSize;
    uintptr_t lowest, highest, processors;
    uint32_t processorCount, processorType, granularity;
    uint16_t level, revision;
};
static_assert(sizeof(SystemInfo) == 48);
MSABI void GetSystemInfo(SystemInfo* info) {
    const auto count = uint32_t(sysconf(_SC_NPROCESSORS_ONLN));
    *info = {9, 0, 4096, 0x10000, 0x7ffffffeffff, count >= 64 ? ~uintptr_t(0) : (uintptr_t(1) << count) - 1, count, 8664, 65536, 6, 0};
}

// ---- Time
int64_t now(clockid_t clock) {
    timespec time;
    clock_gettime(clock, &time);
    return time.tv_sec * 1'000'000'000ll + time.tv_nsec;
}
// In nanoseconds, like the clock calibration of our D3D12, which XeLL compares it with.
MSABI int32_t QueryPerformanceCounter(int64_t* out) { return *out = now(CLOCK_MONOTONIC), 1; }
MSABI int32_t QueryPerformanceFrequency(int64_t* out) { return *out = 1'000'000'000, 1; }
MSABI void GetSystemTimeAsFileTime(uint32_t* out) {
    const auto time = now(CLOCK_REALTIME) / 100 + 116444736000000000ll; // In 100 ns since 1601.
    std::memcpy(out, &time, 8);
}

// ---- Memory
MSABI void* GetProcessHeap() { return const_cast<uint8_t*>(program); }
MSABI void* HeapAlloc(void*, uint32_t flags, size_t size) {
    auto memory = flags & 8 ? std::calloc(1, size ? size : 1) : std::malloc(size ? size : 1);
    return memory ? memory : failed(errorNotEnoughMemory, nullptr);
}
MSABI int32_t HeapFree(void*, uint32_t, void* memory) { return std::free(memory), 1; }
MSABI void* LocalFree(void* memory) { return std::free(memory), nullptr; }

struct Region {
    uintptr_t begin, end;
    int protection;
    bool mapped, file;
};
Region regionAt(uintptr_t address) {
    Region region{0, 0x7ffffffff000, 0, false, false};
    auto maps = std::fopen("/proc/self/maps", "re");
    if (!maps) return region;
    char line[PATH_MAX + 128], mode[5];
    for (uintptr_t begin, end, inode; std::fgets(line, sizeof line, maps);) {
        if (std::sscanf(line, "%lx-%lx %4s %*x %*s %lu", &begin, &end, mode, &inode) != 4) continue;
        if (end <= address) {
            region.begin = end;
            continue;
        }
        if (begin <= address)
            region = {begin, end, (mode[0] == 'r' ? PROT_READ : 0) | (mode[1] == 'w' ? PROT_WRITE : 0) | (mode[2] == 'x' ? PROT_EXEC : 0), true, inode != 0};
        else region.end = begin;
        break;
    }
    std::fclose(maps);
    return region;
}
uint32_t windowsProtection(int bits) {
    const uint32_t plain = bits & PROT_WRITE ? 4 : bits & PROT_READ ? 2 : 1; // PAGE_READWRITE, READONLY, NOACCESS
    return bits & PROT_EXEC ? plain << 4 : plain;
}
struct MemoryInformation {
    uintptr_t base, allocationBase;
    uint32_t allocationProtection, partition;
    size_t size;
    uint32_t state, protection, type, padding;
};
static_assert(sizeof(MemoryInformation) == 48);
MSABI size_t VirtualQuery(const void* address, MemoryInformation* out, size_t size) {
    if (size < sizeof *out) return failed(errorInsufficientBuffer, size_t(0));
    const auto region = regionAt(uintptr_t(address));
    const auto start = uintptr_t(address) & ~uintptr_t(4095);
    *out = {start, 0, 0, 0, region.end - start, 0x10000, 1, 0, 0}; // MEM_FREE
    if (region.mapped) {
        auto image = imageAt(uintptr_t(address));
        const auto protection = windowsProtection(region.protection);
        *out = {start, image ? uintptr_t(image->base) : region.begin, protection, 0, region.end - start,
                0x1000, protection, image ? 0x1000000u : region.file ? 0x40000u : 0x20000u, 0};
    }
    return sizeof *out;
}
MSABI int32_t VirtualProtect(void* address, size_t size, uint32_t wanted, uint32_t* before) {
    if (!before || !size) return failed(errorInvalidParameter, 0);
    const auto from = uintptr_t(address) & ~uintptr_t(4095), to = (uintptr_t(address) + size + 4095) & ~uintptr_t(4095);
    const uint32_t plain = wanted & 0xf0 ? wanted >> 4 & 0xf : wanted & 0xf; // Executable kinds are the plain ones, shifted.
    const int bits = (plain & 14 ? PROT_READ : 0) | (plain & 12 ? PROT_WRITE : 0) | (wanted & 0xf0 ? PROT_EXEC : 0);
    *before = windowsProtection(regionAt(from).protection);
    return mprotect(reinterpret_cast<void*>(from), to - from, bits) ? failed(errorInvalidAddress, 0) : 1;
}

// ---- Text
template <class Out, class In> int32_t convert(const std::basic_string<Out>& text, bool bad, In, Out* out, int32_t size) {
    if (bad) return failed(errorNoUnicodeTranslation, 0);
    if (!size) return int32_t(text.size());
    if (text.size() > size_t(size)) return failed(errorInsufficientBuffer, 0);
    std::memcpy(out, text.data(), text.size() * sizeof(Out));
    return int32_t(text.size());
}
// Every code page is taken for UTF-8. A length below zero means "with the terminator".
MSABI int32_t MultiByteToWideChar(uint32_t, uint32_t flags, const char* text, int32_t length, char16_t* out, int32_t size) {
    if (!text || !length) return failed(errorInvalidParameter, 0);
    const auto wide = widen({text, length < 0 ? std::strlen(text) + 1 : size_t(length)});
    return convert(wide, flags & 8 && wide.find(u'\xfffd') != wide.npos, 0, out, size);
}
MSABI int32_t WideCharToMultiByte(uint32_t, uint32_t flags, const char16_t* text, int32_t length, char* out, int32_t size, const char*, int32_t* replaced) {
    if (!text || !length) return failed(errorInvalidParameter, 0);
    const auto bytes = narrow(std::u16string_view(text, length < 0 ? std::char_traits<char16_t>::length(text) + 1 : size_t(length)));
    const bool bad = bytes.find("\xef\xbf\xbd") != bytes.npos;
    if (replaced) *replaced = bad;
    return convert(bytes, flags & 0x80 && bad, 0, out, size);
}

// ---- Events. The handle is the number of an eventfd: whoever writes to it, such as a D3D12 fence, sets the event.
struct Events {
    std::mutex lock;
    std::unordered_map<int, bool> manual; // Which ones stay set after a wait.
};
Events& events() {
    static auto& all = *new Events;
    return all;
}
int eventOf(void* handle, bool* manual = nullptr) { // -1 when it is none.
    auto& all = events();
    std::lock_guard hold(all.lock);
    auto found = uintptr_t(handle) > INT_MAX ? all.manual.end() : all.manual.find(int(uintptr_t(handle)));
    if (found == all.manual.end()) return failed(errorInvalidHandle, -1);
    if (manual) *manual = found->second;
    return found->first;
}
MSABI void* CreateEventA(void*, int32_t manual, int32_t set, const char*) {
    int event = eventfd(!!set, EFD_CLOEXEC | EFD_NONBLOCK);
    if (!event) event = fcntl(0, F_DUPFD_CLOEXEC, 3), close(0); // Zero means failure to Windows.
    if (event < 0) return failed(errorTooManyFiles, nullptr);
    auto& all = events();
    std::lock_guard hold(all.lock);
    all.manual[event] = manual;
    return reinterpret_cast<void*>(uintptr_t(event));
}
MSABI void* CreateEventW(void* security, int32_t manual, int32_t set, const char16_t*) { return CreateEventA(security, manual, set, nullptr); }
MSABI int32_t CloseHandle(void* handle) {
    if (intptr_t(handle) < 0) return 1; // The process and thread themselves.
    const int event = eventOf(handle);
    if (event < 0) return 0;
    auto& all = events();
    std::lock_guard hold(all.lock);
    all.manual.erase(event);
    return !close(event);
}
MSABI int32_t SetEvent(void* handle) {
    const int event = eventOf(handle);
    return event >= 0 && !eventfd_write(event, 1);
}
MSABI int32_t ResetEvent(void* handle) {
    const int event = eventOf(handle);
    eventfd_t count;
    if (event >= 0) eventfd_read(event, &count); // Fails when it is not set, which is fine.
    return event >= 0;
}
MSABI uint32_t WaitForSingleObject(void* handle, uint32_t milliseconds) {
    bool manual;
    pollfd event{eventOf(handle, &manual), POLLIN, 0};
    if (event.fd < 0) return ~0u;
    const auto end = now(CLOCK_MONOTONIC) + milliseconds * 1'000'000ll;
    for (;;) {
        const auto left = std::max<int64_t>(end - now(CLOCK_MONOTONIC), 0);
        const timespec limit{left / 1'000'000'000, left % 1'000'000'000};
        const int ready = ppoll(&event, 1, milliseconds == ~0u ? nullptr : &limit, nullptr);
        eventfd_t count;
        // Of several waiters only one gets to read. The others go on waiting.
        if (ready > 0 && (manual || !eventfd_read(event.fd, &count))) return 0;
        if (!ready) return 258; // WAIT_TIMEOUT
        if (ready < 0 && errno != EINTR) return failed(errorInvalidHandle, ~0u);
    }
}
MSABI uint32_t WaitForSingleObjectEx(void* handle, uint32_t milliseconds, int32_t) { return WaitForSingleObject(handle, milliseconds); }

// ---- Locks. They live in the DLL's own memory.
static_assert(sizeof(pthread_mutex_t) == 40); // As large as a CRITICAL_SECTION.
MSABI int32_t InitializeCriticalSectionAndSpinCount(pthread_mutex_t* section, uint32_t) {
    pthread_mutexattr_t recursive;
    pthread_mutexattr_init(&recursive);
    pthread_mutexattr_settype(&recursive, PTHREAD_MUTEX_RECURSIVE);
    return !pthread_mutex_init(section, &recursive);
}
MSABI void DeleteCriticalSection(pthread_mutex_t* section) { pthread_mutex_destroy(section); }
MSABI void EnterCriticalSection(pthread_mutex_t* section) { pthread_mutex_lock(section); }
MSABI void LeaveCriticalSection(pthread_mutex_t* section) { pthread_mutex_unlock(section); }

// A pointer-sized word that starts as zero: -1 with a writer, otherwise the number of readers.
using SlimLock = std::atomic<int32_t>;
MSABI uint8_t TryAcquireSRWLockExclusive(SlimLock* lock) {
    int32_t open = 0;
    return lock->compare_exchange_strong(open, -1, std::memory_order_acquire);
}
MSABI uint8_t TryAcquireSRWLockShared(SlimLock* lock) {
    auto readers = lock->load(std::memory_order_relaxed);
    while (readers >= 0)
        if (lock->compare_exchange_weak(readers, readers + 1, std::memory_order_acquire)) return 1;
    return 0;
}
MSABI void AcquireSRWLockExclusive(SlimLock* lock) {
    while (!TryAcquireSRWLockExclusive(lock))
        if (auto taken = lock->load()) lock->wait(taken);
}
MSABI void AcquireSRWLockShared(SlimLock* lock) {
    while (!TryAcquireSRWLockShared(lock)) lock->wait(-1);
}
MSABI void ReleaseSRWLockExclusive(SlimLock* lock) {
    lock->store(0);
    lock->notify_all();
}
MSABI void ReleaseSRWLockShared(SlimLock* lock) {
    if (lock->fetch_sub(1) == 1) lock->notify_all();
}

// A condition variable counts its wake-ups. Sleeping ends when the count has moved on.
using Condition = std::atomic<uint32_t>;
int32_t sleep(Condition* condition, uint32_t seen, uint32_t milliseconds) {
    timespec limit{milliseconds / 1000, milliseconds % 1000 * 1'000'000l};
    if (!syscall(SYS_futex, condition, FUTEX_WAIT_PRIVATE, seen, milliseconds == ~0u ? nullptr : &limit, nullptr, 0) || errno != ETIMEDOUT) return 1;
    lastError() = 1460; // ERROR_TIMEOUT
    return 0;
}
MSABI int32_t SleepConditionVariableCS(Condition* condition, pthread_mutex_t* section, uint32_t milliseconds) {
    const auto seen = condition->load();
    LeaveCriticalSection(section);
    const auto woken = sleep(condition, seen, milliseconds);
    EnterCriticalSection(section);
    return woken;
}
MSABI int32_t SleepConditionVariableSRW(Condition* condition, SlimLock* lock, uint32_t milliseconds, uint32_t shared) {
    const auto seen = condition->load();
    shared ? ReleaseSRWLockShared(lock) : ReleaseSRWLockExclusive(lock);
    const auto woken = sleep(condition, seen, milliseconds);
    shared ? AcquireSRWLockShared(lock) : AcquireSRWLockExclusive(lock);
    return woken;
}
MSABI void WakeConditionVariable(Condition* condition) {
    ++*condition;
    syscall(SYS_futex, condition, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
}
MSABI void WakeAllConditionVariable(Condition* condition) {
    ++*condition;
    syscall(SYS_futex, condition, FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0);
}

// 0: not begun, 1: somebody is at it, otherwise the result with bit 1 set.
using Once = std::atomic<uint64_t>;
MSABI int32_t InitOnceBeginInitialize(Once* once, uint32_t flags, int32_t* pending, void** context) {
    for (;;) {
        uint64_t state = 0;
        if (flags & 1 ? (state = once->load()) < 2 : once->compare_exchange_strong(state, 1)) {
            *pending = 1;
            return !(flags & 1); // Only asked whether it is done.
        }
        if (state & 2) {
            *pending = 0;
            if (context) *context = reinterpret_cast<void*>(state & ~uint64_t(3));
            return 1;
        }
        once->wait(1);
    }
}
MSABI int32_t InitOnceComplete(Once* once, uint32_t flags, void* context) {
    once->store(flags & 4 ? 0 : uint64_t(context) | 2); // INIT_ONCE_INIT_FAILED lets the next one try.
    once->notify_all();
    return 1;
}
MSABI void InitializeSListHead(void* list) { std::memset(list, 0, 16); }

// ---- Event tracing: accepted, and nobody listens.
MSABI uint32_t EventRegister(const void*, void*, void*, uint64_t* handle) { return *handle = 0, 0; }
MSABI uint32_t EventUnregister(uint64_t) { return 0; }
MSABI uint32_t EventSetInformation(uint64_t, uint32_t, void*, uint32_t) { return 0; }
MSABI uint32_t EventWriteTransfer(uint64_t, const void*, const void*, const void*, uint32_t, void*) { return 0; }

#define ENTRY(function) {#function, reinterpret_cast<void*>(&function)}
const Export table[] = {
    ENTRY(AcquireSRWLockExclusive), ENTRY(AcquireSRWLockShared), ENTRY(CloseHandle), ENTRY(CreateEventA),
    ENTRY(CreateEventW), ENTRY(DeleteCriticalSection), ENTRY(DisableThreadLibraryCalls), ENTRY(EnterCriticalSection),
    ENTRY(EventRegister), ENTRY(EventSetInformation), ENTRY(EventUnregister), ENTRY(EventWriteTransfer),
    ENTRY(FormatMessageA), ENTRY(FreeLibrary), ENTRY(GetCurrentProcess), ENTRY(GetCurrentProcessId),
    ENTRY(GetCurrentThreadId), ENTRY(GetLastError), ENTRY(GetModuleFileNameA), ENTRY(GetModuleFileNameW),
    ENTRY(GetModuleHandleA), ENTRY(GetModuleHandleExA), ENTRY(GetModuleHandleExW), ENTRY(GetModuleHandleW),
    ENTRY(GetProcAddress), ENTRY(GetProcessHeap), ENTRY(GetStartupInfoW), ENTRY(GetSystemInfo),
    ENTRY(GetSystemTimeAsFileTime), ENTRY(HeapAlloc), ENTRY(HeapFree), ENTRY(InitOnceBeginInitialize),
    ENTRY(InitOnceComplete), ENTRY(InitializeCriticalSectionAndSpinCount), ENTRY(InitializeSListHead), ENTRY(IsDebuggerPresent),
    ENTRY(IsProcessorFeaturePresent), ENTRY(K32EnumProcessModules), ENTRY(K32GetModuleFileNameExW), ENTRY(LeaveCriticalSection),
    ENTRY(LoadLibraryA), ENTRY(LoadLibraryExA), ENTRY(LoadLibraryExW), ENTRY(LoadLibraryW),
    ENTRY(LocalFree), ENTRY(MultiByteToWideChar), ENTRY(OutputDebugStringA), ENTRY(OutputDebugStringW),
    ENTRY(QueryPerformanceCounter), ENTRY(QueryPerformanceFrequency), ENTRY(ReleaseSRWLockExclusive), ENTRY(ReleaseSRWLockShared),
    ENTRY(ResetEvent), ENTRY(SetEvent), ENTRY(SetLastError), ENTRY(SetUnhandledExceptionFilter),
    ENTRY(SleepConditionVariableCS), ENTRY(SleepConditionVariableSRW), ENTRY(TerminateProcess), ENTRY(TryAcquireSRWLockExclusive),
    ENTRY(TryAcquireSRWLockShared), ENTRY(UnhandledExceptionFilter), ENTRY(VirtualProtect), ENTRY(VirtualQuery),
    ENTRY(WaitForSingleObject), ENTRY(WaitForSingleObjectEx), ENTRY(WakeAllConditionVariable), ENTRY(WakeConditionVariable),
    ENTRY(WideCharToMultiByte),
};
} // namespace

std::span<const Export> win32Exports() { return table; }
} // namespace sotr::host
