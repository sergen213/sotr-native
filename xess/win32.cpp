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
#include <strings.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/resource.h>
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
    {"d3d12.dll", "D3D12CreateRootSignatureDeserializer"}, // All of it that Super Resolution on Vulkan needs.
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
    trace("LoadLibrary(%s, %x) = %p", path.c_str(), flags, found);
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
    return found ? found : failed(errorModuleNotFound, nullptr, name);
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
    if (found) return found;
    if (tracing()) trace("%s has no %s", modulePath(handle).c_str(), ordinal ? "(ordinal)" : name);
    lastError() = errorProcedureNotFound;
    return nullptr;
}

// ---- Process, thread and errors
MSABI uint32_t GetLastError() { return lastError(); }
MSABI void SetLastError(uint32_t error) { lastError() = error; }
MSABI void* GetCurrentProcess() { return reinterpret_cast<void*>(intptr_t(-1)); }
MSABI uint32_t GetCurrentProcessId() { return getpid(); }
MSABI uint32_t GetCurrentThreadId() { return gettid(); }
MSABI int32_t TerminateProcess(void*, uint32_t code) {
    char reason[80];
    std::snprintf(reason, sizeof reason, "a DLL wanted to end the process with code %u", code);
    escape(reason); // It ends its own call instead.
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
    trace("%s", text ? text : "");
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
// Windows' 10 MHz: with a faster counter xellSleep never returns. The C++ library's _Query_perf_* and the clock
// calibration of our D3D12, which XeLL compares it with, must keep the same unit.
MSABI int32_t QueryPerformanceCounter(int64_t* out) { return *out = now(CLOCK_MONOTONIC) / 100, 1; }
MSABI int32_t QueryPerformanceFrequency(int64_t* out) { return *out = 10'000'000, 1; }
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

// ---- Handles. An event is an eventfd: whoever writes to it, such as a D3D12 fence, sets it.
struct Handles {
    std::mutex lock;
    std::unordered_map<int, Handle> table;
};
Handles& handles() {
    static auto& all = *new Handles;
    return all;
}
} // namespace

void* addHandle(int descriptor, Handle handle) {
    if (!descriptor) descriptor = fcntl(0, F_DUPFD_CLOEXEC, 3), close(0); // Zero means failure to Windows.
    if (descriptor < 0) return failed(errorTooManyFiles, nullptr);
    auto& all = handles();
    std::lock_guard hold(all.lock);
    all.table[descriptor] = std::move(handle);
    return reinterpret_cast<void*>(uintptr_t(descriptor));
}
int descriptorOf(void* handle, Handle* out) {
    auto& all = handles();
    std::lock_guard hold(all.lock);
    auto found = uintptr_t(handle) > INT_MAX ? all.table.end() : all.table.find(int(uintptr_t(handle)));
    if (found == all.table.end()) return failed(errorInvalidHandle, -1);
    if (out) *out = found->second;
    return found->first;
}

namespace {
MSABI void* CreateEventA(void*, int32_t manual, int32_t set, const char*) {
    return addHandle(eventfd(!!set, EFD_CLOEXEC | EFD_NONBLOCK), {Handle::event, !!manual});
}
MSABI void* CreateEventW(void* security, int32_t manual, int32_t set, const char16_t*) { return CreateEventA(security, manual, set, nullptr); }
MSABI int32_t CloseHandle(void* handle) {
    if (handle == GetCurrentProcess()) return 1;
    Handle gone;
    const int descriptor = descriptorOf(handle, &gone);
    if (descriptor < 0) return 0;
    auto& all = handles();
    std::lock_guard hold(all.lock);
    all.table.erase(descriptor);
    if (gone.temporary) std::remove(gone.path.c_str());
    return !close(descriptor);
}
MSABI int32_t DuplicateHandle(void*, void* handle, void*, void** out, uint32_t, int32_t, uint32_t flags) {
    if (!out) return failed(errorInvalidParameter, 0);
    if (handle == GetCurrentProcess()) return *out = handle, 1;
    Handle copy;
    const int descriptor = descriptorOf(handle, &copy);
    if (descriptor < 0) return 0;
    copy.temporary = false;
    *out = addHandle(fcntl(descriptor, F_DUPFD_CLOEXEC, 3), std::move(copy)); // Shares the counter, so it is the same event.
    if (flags & 1) CloseHandle(handle); // DUPLICATE_CLOSE_SOURCE
    return *out != nullptr;
}
MSABI int32_t SetEvent(void* handle) {
    const int event = descriptorOf(handle);
    return event >= 0 && !eventfd_write(event, 1);
}
MSABI int32_t ResetEvent(void* handle) {
    const int event = descriptorOf(handle);
    eventfd_t count;
    if (event >= 0) eventfd_read(event, &count); // Fails when it is not set, which is fine.
    return event >= 0;
}
MSABI uint32_t WaitForSingleObject(void* handle, uint32_t milliseconds) {
    Handle waited;
    pollfd event{descriptorOf(handle, &waited), POLLIN, 0};
    if (event.fd < 0) return ~0u;
    const auto end = now(CLOCK_MONOTONIC) + milliseconds * 1'000'000ll;
    for (;;) {
        const auto left = std::max<int64_t>(end - now(CLOCK_MONOTONIC), 0);
        const timespec limit{left / 1'000'000'000, left % 1'000'000'000};
        const int ready = ppoll(&event, 1, milliseconds == ~0u ? nullptr : &limit, nullptr);
        eventfd_t count;
        // Of several waiters only one gets to read. The others go on waiting.
        if (ready > 0 && (waited.manual || !eventfd_read(event.fd, &count))) return 0;
        if (!ready) return 258; // WAIT_TIMEOUT
        if (ready < 0 && errno != EINTR) return failed(errorInvalidHandle, ~0u);
    }
}
MSABI uint32_t WaitForSingleObjectEx(void* handle, uint32_t milliseconds, int32_t) { return WaitForSingleObject(handle, milliseconds); }

// ---- Threads
struct Start {
    uint32_t MSABI (*function)(void*);
    void* argument;
    std::shared_ptr<Handle::Thread> thread;
    int finished; // An eventfd of its own, as the handle may be closed first.
};
MSABI void* _beginthreadex(void*, uint32_t stack, uint32_t MSABI (*function)(void*), void* argument, uint32_t flags, uint32_t* id) {
    auto refuse = [](int error) {
        trace("_beginthreadex failed with %d", error);
        crtErrno() = error;
        return nullptr;
    };
    if (!function || flags & 4) return refuse(EINVAL); // Nobody imports ResumeThread, so nobody starts suspended.
    const int event = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    const int finished = event < 0 ? -1 : fcntl(event, F_DUPFD_CLOEXEC, 3);
    if (finished < 0) return event < 0 ? 0 : close(event), refuse(EAGAIN);
    auto thread = std::make_shared<Handle::Thread>();
    auto start = new Start{function, argument, thread, finished};
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    size_t usual;
    pthread_attr_getstacksize(&attributes, &usual);
    if (stack > usual) pthread_attr_setstacksize(&attributes, (stack + 65535ull) & ~65535ull);
    pthread_t created;
    const int error = pthread_create(&created, &attributes, [](void* p) -> void* {
        std::unique_ptr<Start> start(static_cast<Start*>(p));
        start->thread->id = gettid();
        start->thread->id.notify_all();
        // An exception nobody catches ends this thread, not the game.
        struct End { // After the DLLs' own thread clean-up, as on Windows. Destroyed in reverse order of first use.
            std::shared_ptr<Handle::Thread> thread;
            int finished = -1;
            uint32_t result = ~0u;
            ~End() {
                if (finished < 0) return;
                thread->result = result;
                eventfd_write(finished, 1);
                close(finished);
            }
        };
        thread_local End end;
        end.thread = start->thread, end.finished = start->finished;
        enterThread();
        struct Run {
            Start& start;
            uint32_t result;
        } run{*start, ~0u};
        guarded([](void* p) { auto& run = *static_cast<Run*>(p); run.result = run.start.function(run.start.argument); }, &run);
        end.result = run.result;
        return nullptr;
    }, start);
    pthread_attr_destroy(&attributes);
    if (error) {
        delete start;
        close(event), close(finished);
        return refuse(EAGAIN);
    }
    thread->id.wait(0);
    if (id) *id = thread->id;
    return addHandle(event, {Handle::thread, true, thread});
}
const Handle::Thread* threadOf(void* handle, Handle& held) {
    if (descriptorOf(handle, &held) < 0) return nullptr;
    return held.running ? held.running.get() : failed(errorInvalidHandle, nullptr);
}
MSABI int32_t GetExitCodeThread(void* handle, uint32_t* out) {
    Handle held;
    auto thread = threadOf(handle, held);
    if (thread) *out = thread->result;
    return thread != nullptr;
}
MSABI int32_t SetThreadPriority(void* handle, int32_t priority) {
    Handle held;
    auto thread = threadOf(handle, held);
    if (!thread) return 0;
    // Windows' -2 to 2, and 15 for "time critical", as nice values. Raising it takes a permission most users lack.
    // It is a hint, and a DLL cannot do anything about a refusal, so that is only traced.
    const int nice = priority >= 15 ? -15 : priority <= -15 ? 19 : -5 * priority;
    if (thread->result == 259 && setpriority(PRIO_PROCESS, thread->id, nice)) trace("thread priority %d is not permitted", priority);
    return 1;
}
MSABI int32_t SetThreadDescription(void* handle, const char16_t* name) {
    Handle held;
    auto thread = threadOf(handle, held);
    if (!thread) return int32_t(0x80070006); // The HRESULT for an invalid handle.
    const int file = open(("/proc/self/task/" + std::to_string(thread->id) + "/comm").c_str(), O_WRONLY | O_CLOEXEC);
    if (file < 0) return 0; // Already over.
    const auto text = narrow(name).substr(0, 15);
    if (write(file, text.data(), text.size()) < 0) trace("a thread cannot be named %s", text.c_str());
    close(file);
    return 0;
}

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
    lastError() = errorTimeout;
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

// ---- Resources: a tree of three levels, by type, name and language.
struct ResourceEntry {
    uint32_t name, offset; // The top bit marks a text name and a further level.
};
struct ResourceData {
    uint32_t address, size, codePage, reserved;
};
const ResourceEntry* resourceEntry(const uint8_t* root, uint32_t level, const char* wanted) { // Null for `wanted` takes the first.
    const auto counts = reinterpret_cast<const uint16_t*>(root + level + 12);
    const auto entries = reinterpret_cast<const ResourceEntry*>(root + level + 16);
    uint32_t number = uintptr_t(wanted) < 0x10000 ? uint32_t(uintptr_t(wanted)) : wanted[0] == '#' ? uint32_t(std::atoi(wanted + 1)) : 0;
    for (int i = 0; i < counts[0] + counts[1]; ++i) {
        if (!wanted) return &entries[i];
        if (!(entries[i].name >> 31)) {
            if (number && entries[i].name == number) return &entries[i];
        } else if (!number) {
            auto name = reinterpret_cast<const char16_t*>(root + (entries[i].name & 0x7fffffff)); // Its length, then the text.
            if (!strcasecmp(narrow(std::u16string_view(name + 1, name[0])).c_str(), wanted)) return &entries[i];
        }
    }
    return nullptr;
}
MSABI const ResourceData* FindResourceA(void* handle, const char* name, const char* type) {
    auto module = moduleAt(uintptr_t(handle));
    auto root = module && name && type ? resources(*module) : nullptr;
    uint32_t level = 0;
    for (auto wanted : {type, name, static_cast<const char*>(nullptr)}) {
        auto entry = root ? resourceEntry(root, level, wanted) : nullptr;
        if (!entry || !(entry->offset >> 31) != !wanted) return failed(errorResourceNotFound, nullptr);
        level = entry->offset & 0x7fffffff;
    }
    return reinterpret_cast<const ResourceData*>(root + level);
}
MSABI uint32_t SizeofResource(void*, const ResourceData* resource) { return resource ? resource->size : failed(errorInvalidParameter, 0u); }
MSABI const void* LoadResource(void* handle, const ResourceData* resource) {
    auto module = moduleAt(uintptr_t(handle));
    return module && resource ? module->image.base + resource->address : failed(errorInvalidParameter, nullptr);
}
MSABI const void* LockResource(const void* data) { return data; }

// ---- GUIDs as text
struct Guid {
    uint32_t a;
    uint16_t b, c;
    uint8_t d[8];
};
MSABI int32_t StringFromGUID2(const Guid& id, char16_t* out, int32_t space) {
    if (space < 39) return 0;
    char text[40];
    std::snprintf(text, sizeof text, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", id.a, id.b, id.c, id.d[0], id.d[1], id.d[2], id.d[3],
                  id.d[4], id.d[5], id.d[6], id.d[7]);
    std::copy_n(text, 39, out);
    return 39;
}
MSABI int32_t IIDFromString(const char16_t* text, Guid* out) {
    *out = {};
    if (!text) return 0; // The null GUID, by its documentation.
    const auto plain = narrow(text);
    Guid id;
    int end = 0;
    auto& d = id.d;
    if (plain.size() != 38 || plain.find_first_of(" +xX") != plain.npos ||
        std::sscanf(plain.c_str(), "{%8x-%4hx-%4hx-%2hhx%2hhx-%2hhx%2hhx%2hhx%2hhx%2hhx%2hhx}%n", &id.a, &id.b, &id.c, &d[0], &d[1], &d[2], &d[3],
                    &d[4], &d[5], &d[6], &d[7], &end) != 11 || end != 38)
        return failed(errorInvalidParameter, int32_t(0x80070057), plain); // E_INVALIDARG
    *out = id;
    return 0;
}

// ---- The registry: empty.
MSABI uint32_t RegOpenKeyExA(void*, const char* key, uint32_t, uint32_t, void** out) {
    if (out) *out = nullptr;
    trace("RegOpenKeyExA(%s): there is no registry", key ? key : "");
    return errorFileNotFound;
}
MSABI uint32_t RegCloseKey(void*) { return 0; }
MSABI uint32_t RegEnumKeyExA(void*, uint32_t, char*, uint32_t*, uint32_t*, char*, uint32_t*, void*) { return errorInvalidHandle; }
MSABI uint32_t RegGetValueA(void*, const char* key, const char* value, uint32_t, uint32_t*, void*, uint32_t*) {
    trace("RegGetValueA(%s, %s): there is no registry", key ? key : "", value ? value : "");
    return errorFileNotFound;
}
MSABI uint32_t RegQueryInfoKeyA(void*, char*, uint32_t*, uint32_t*, uint32_t*, uint32_t*, uint32_t*, uint32_t*, uint32_t*, uint32_t*, uint32_t*, void*) {
    return errorInvalidHandle;
}

// ---- Windows' device tree and driver store. The DLLs look for Intel's driver there.
enum { configNoSuchDevice = 0x0d, configNotImplemented = 0x20 };
MSABI uint32_t CM_Get_Device_ID_List_SizeW(uint32_t* size, const char16_t* filter, uint32_t) {
    if (size) *size = 0;
    if (tracing()) trace("CM_Get_Device_ID_List_SizeW(%s): there is no device tree", narrow(filter).c_str());
    return configNotImplemented;
}
MSABI uint32_t CM_Get_Device_ID_ListW(const char16_t*, char16_t* out, uint32_t space, uint32_t) {
    if (out && space) *out = 0;
    return configNotImplemented;
}
MSABI uint32_t CM_Locate_DevNodeW(uint32_t* node, const char16_t* id, uint32_t) {
    if (node) *node = 0;
    if (tracing()) trace("CM_Locate_DevNodeW(%s): there is no device tree", narrow(id).c_str());
    return configNoSuchDevice;
}
MSABI uint32_t CM_Get_DevNode_PropertyW(uint32_t, const void*, uint32_t*, uint8_t*, uint32_t* size, uint32_t) {
    if (size) *size = 0;
    return configNoSuchDevice;
}
MSABI uint32_t CM_MapCrToWin32Err(uint32_t result, uint32_t otherwise) {
    return !result ? 0 : result == configNoSuchDevice ? uint32_t(errorNotFound) : result == configNotImplemented ? uint32_t(errorCallNotImplemented) : otherwise;
}
MSABI int32_t SetupGetInfDriverStoreLocationW(const char16_t* file, const void*, const char16_t*, char16_t*, uint32_t, uint32_t* needed) {
    if (needed) *needed = 0;
    return failed(errorFileNotFound, 0, narrow(file));
}

// ---- The window and its monitor. There is one of each.
std::mutex windowLock;
Window window;
Window currentWindow() {
    std::lock_guard hold(windowLock);
    return window;
}
struct Rectangle {
    int32_t left, top, right, bottom;
};
struct MonitorInformation {
    uint32_t size;
    Rectangle monitor, work;
    uint32_t flags;
    char device[32]; // Only when `size` says so.
};
static_assert(sizeof(MonitorInformation) == 72);
struct DisplayMode { // DEVMODEA
    char device[32];
    uint16_t version, driverVersion, size, extraSize;
    uint32_t fields;
    uint8_t position[16];
    int16_t printer[5];
    char form[32];
    uint16_t pixelsPerInch;
    uint32_t bitsPerPixel, width, height, flags, hertz;
    uint32_t rest[8];
};
static_assert(sizeof(DisplayMode) == 156 && offsetof(DisplayMode, hertz) == 120);
constexpr char display[] = "\\\\.\\DISPLAY1";
MSABI void* MonitorFromWindow(void*, uint32_t) { return currentWindow().width ? reinterpret_cast<void*>(1) : failed(errorNotSupported, nullptr); }
MSABI int32_t GetClientRect(void*, Rectangle* out) {
    const auto now = currentWindow();
    if (!now.width) return failed(errorNotSupported, 0);
    *out = {0, 0, int32_t(now.width), int32_t(now.height)};
    return 1;
}
MSABI int32_t GetMonitorInfoA(void*, MonitorInformation* out) {
    const auto now = currentWindow();
    if (!now.width) return failed(errorNotSupported, 0);
    if (out->size != 72 && out->size != 40) return failed(errorInvalidParameter, 0);
    out->monitor = out->work = {0, 0, int32_t(now.width), int32_t(now.height)};
    out->flags = 1; // The primary one.
    if (out->size == 72) std::memcpy(out->device, display, sizeof display);
    return 1;
}
MSABI int32_t EnumDisplaySettingsA(const char*, uint32_t mode, DisplayMode* out) {
    const auto now = currentWindow();
    // Below the "current" and "stored" modes come numbered ones, of which there is one.
    if (!now.width || (mode && mode < ~1u)) return failed(errorNotSupported, 0);
    std::memcpy(out->device, display, sizeof display);
    out->fields = 0x7c0000; // The five below.
    out->bitsPerPixel = 32, out->width = now.width, out->height = now.height, out->flags = 0, out->hertz = now.hertz;
    return 1;
}

// ---- Event tracing: accepted, and nobody listens.
MSABI uint32_t EventActivityIdControl(uint32_t, void*) { return 0; }
MSABI uint32_t EventRegister(const void*, void*, void*, uint64_t* handle) { return *handle = 0, 0; }
MSABI uint32_t EventUnregister(uint64_t) { return 0; }
MSABI uint32_t EventSetInformation(uint64_t, uint32_t, void*, uint32_t) { return 0; }
MSABI uint32_t EventWriteTransfer(uint64_t, const void*, const void*, const void*, uint32_t, void*) { return 0; }

const Export table[] = {
    ENTRY(AcquireSRWLockExclusive), ENTRY(AcquireSRWLockShared), ENTRY(CM_Get_DevNode_PropertyW), ENTRY(CM_Get_Device_ID_ListW),
    ENTRY(CM_Get_Device_ID_List_SizeW), ENTRY(CM_Locate_DevNodeW), ENTRY(CM_MapCrToWin32Err), ENTRY(CloseHandle), ENTRY(CreateEventA),
    ENTRY(CreateEventW), ENTRY(DeleteCriticalSection), ENTRY(DisableThreadLibraryCalls), ENTRY(DuplicateHandle),
    ENTRY(EnterCriticalSection), ENTRY(EnumDisplaySettingsA), ENTRY(EventActivityIdControl), ENTRY(EventRegister),
    ENTRY(EventSetInformation), ENTRY(EventUnregister), ENTRY(EventWriteTransfer), ENTRY(FindResourceA), ENTRY(FormatMessageA),
    ENTRY(FreeLibrary), ENTRY(GetClientRect), ENTRY(GetCurrentProcess), ENTRY(GetCurrentProcessId), ENTRY(GetCurrentThreadId),
    ENTRY(GetExitCodeThread), ENTRY(GetLastError), ENTRY(GetModuleFileNameA), ENTRY(GetModuleFileNameW), ENTRY(GetModuleHandleA),
    ENTRY(GetModuleHandleExA), ENTRY(GetModuleHandleExW), ENTRY(GetModuleHandleW), ENTRY(GetMonitorInfoA), ENTRY(GetProcAddress),
    ENTRY(GetProcessHeap), ENTRY(GetStartupInfoW), ENTRY(GetSystemInfo), ENTRY(GetSystemTimeAsFileTime), ENTRY(HeapAlloc), ENTRY(HeapFree),
    ENTRY(IIDFromString), ENTRY(InitOnceBeginInitialize), ENTRY(InitOnceComplete), ENTRY(InitializeCriticalSectionAndSpinCount),
    ENTRY(InitializeSListHead), ENTRY(IsDebuggerPresent), ENTRY(IsProcessorFeaturePresent), ENTRY(K32EnumProcessModules),
    ENTRY(K32GetModuleFileNameExW), ENTRY(LeaveCriticalSection), ENTRY(LoadLibraryA), ENTRY(LoadLibraryExA), ENTRY(LoadLibraryExW),
    ENTRY(LoadLibraryW), ENTRY(LoadResource), ENTRY(LocalFree), ENTRY(LockResource), ENTRY(MonitorFromWindow), ENTRY(MultiByteToWideChar),
    ENTRY(OutputDebugStringA), ENTRY(OutputDebugStringW), ENTRY(QueryPerformanceCounter), ENTRY(QueryPerformanceFrequency),
    ENTRY(RegCloseKey), ENTRY(RegEnumKeyExA), ENTRY(RegGetValueA), ENTRY(RegOpenKeyExA), ENTRY(RegQueryInfoKeyA),
    ENTRY(ReleaseSRWLockExclusive), ENTRY(ReleaseSRWLockShared), ENTRY(ResetEvent), ENTRY(SetEvent), ENTRY(SetLastError),
    ENTRY(SetThreadDescription), ENTRY(SetThreadPriority), ENTRY(SetUnhandledExceptionFilter), ENTRY(SetupGetInfDriverStoreLocationW),
    ENTRY(SizeofResource), ENTRY(SleepConditionVariableCS), ENTRY(SleepConditionVariableSRW), ENTRY(StringFromGUID2),
    ENTRY(TerminateProcess), ENTRY(TryAcquireSRWLockExclusive), ENTRY(TryAcquireSRWLockShared), ENTRY(UnhandledExceptionFilter),
    ENTRY(VirtualProtect), ENTRY(VirtualQuery), ENTRY(WaitForSingleObject), ENTRY(WaitForSingleObjectEx), ENTRY(WakeAllConditionVariable),
    ENTRY(WakeConditionVariable), ENTRY(WideCharToMultiByte), ENTRY(_beginthreadex),
};
} // namespace

void setWindow(Window now) {
    std::lock_guard hold(windowLock);
    window = now;
}
std::span<const Export> win32Exports() { return table; }
} // namespace sotr::host
