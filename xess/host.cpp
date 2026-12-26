#include "win32.hpp"

#include <algorithm>
#include <asm/prctl.h>
#include <climits>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>
#ifdef __SANITIZE_ADDRESS__
#include <sanitizer/lsan_interface.h>
#endif

namespace sotr::host {
namespace {
constexpr size_t page = 4096, maxModules = 64;

// ---- The parts of the PE format that a loader needs
struct Directory {
    uint32_t address, size;
};
enum { exportTable = 0, importTable = 1, resourceTable = 2, exceptionTable = 3, relocationTable = 5, tlsTable = 9, delayTable = 13 };
struct Headers {
    uint32_t signature;
    uint16_t machine, sections;
    uint32_t time, symbols, symbolCount;
    uint16_t optionalSize, flags;
    // The optional header
    uint16_t magic, linker;
    uint32_t codeSize, dataSize, zeroSize, entry, codeBase;
    uint64_t imageBase;
    uint32_t sectionAlignment, fileAlignment;
    uint16_t versions[6];
    uint32_t reserved, imageSize, headerSize, checksum;
    uint16_t subsystem, dllFlags;
    uint64_t stack[2], heap[2];
    uint32_t loaderFlags, directoryCount;
    Directory directories[16];
};
static_assert(sizeof(Headers) == 264);
struct Section {
    char name[8];
    uint32_t size, address, fileSize, fileOffset, unused[3], flags;
};
struct ExportDirectory {
    uint32_t flags, time, version, name, ordinalBase, functionCount, nameCount, functions, names, ordinals;
};
struct ImportDescriptor {
    uint32_t names, time, forwarder, dll, addresses;
};
struct DelayDescriptor {
    uint32_t relative, dll, handle, addresses, names, bound, unload, time;
};
struct TlsDirectory {
    uint64_t begin, end, index, callbacks;
    uint32_t zeros, flags;
};

// ---- Threads. Windows code finds its thread block (TEB) through GS, which Linux leaves alone.
struct Thread {
    void* exceptionList;
    uintptr_t stackBase, stackLimit;
    void* unused[3];
    Thread* self;
    void* environment;
    uint64_t processId, threadId;
    void* rpc;
    void** tls;
    void* process;
    uint32_t lastError;
    alignas(16) uint8_t rest[0x17d0];
    void* slots[maxModules]; // What `tls` points to: one per module.
};
static_assert(offsetof(Thread, self) == 0x30 && offsetof(Thread, tls) == 0x58 && offsetof(Thread, lastError) == 0x68);

Module* moduleList[maxModules];
std::atomic<size_t> moduleCount;
std::recursive_mutex loading; // Held while DllMain runs, which may load more.
std::mutex registry;          // Guards threads and additions to moduleList. Never held while DLL code runs.
auto& threads = *new std::vector<Thread*>; // Threads outlive the destructors of globals.

thread_local Thread* self;

void notify(Module& module, uint32_t reason) {
    for (auto callback = module.tlsCallbacks; callback && *callback; ++callback) (*callback)(module.image.base, reason, nullptr);
    if (module.entry && module.threadCalls) module.entry(module.image.base, reason, nullptr);
}

// A thread begins (2) or ends (3). Windows never runs two of these at once, nor while a DLL starts.
void tellModules(std::span<Module* const> present, uint32_t reason) {
    if (present.empty()) return;
    std::lock_guard lock(loading);
    for (auto module : present)
        if (module->state == Module::ready) {
            auto run = [&] { notify(*module, reason); };
            guarded([](void* p) { (*static_cast<decltype(run)*>(p))(); }, &run);
        }
}

void* threadData(const Module& module) {
    if (!module.tlsSize) return nullptr;
    auto data = static_cast<uint8_t*>(std::aligned_alloc(64, (module.tlsSize + 63) & ~size_t(63)));
    std::memcpy(data, module.tlsTemplate.data(), module.tlsTemplate.size());
    std::memset(data + module.tlsTemplate.size(), 0, module.tlsSize - module.tlsTemplate.size());
    return data;
}

struct ThreadEnd {
    bool armed = false;
    ~ThreadEnd() {
        // Windows does not detach the thread that ends the process either.
        if (!armed || getpid() == gettid()) return;
        tellModules(modules(), 3);
        {
            std::lock_guard lock(registry);
            std::erase(threads, self);
        }
        for (auto data : self->slots) std::free(data);
        syscall(SYS_arch_prctl, ARCH_SET_GS, 0);
        delete self;
        self = nullptr;
    }
};
thread_local ThreadEnd threadEnd;

// ---- Imports
[[noreturn]] MSABI void missing(const char* dll, const char* name) {
    char reason[256]; // No std::string: escape() does not come back to free it.
    std::snprintf(reason, sizeof reason, "no stand-in for %s!%s", dll, name);
    escape(reason);
}

struct Traps {
    static constexpr size_t size = 32;
    uint8_t* code = nullptr;
    size_t used = 0, space = 0;

    // mov rcx, dll; mov rdx, name; mov rax, missing; jmp rax
    void* add(const char* dll, const char* name) {
        if (used + size > space) {
            seal();
            auto memory = mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (memory == MAP_FAILED) return nullptr; // A call then faults, as it would have to.
            code = static_cast<uint8_t*>(memory), used = 0, space = page;
        }
        auto at = code + used, out = at;
        used += size;
        auto load = [&](uint8_t reg, auto value) {
            *out++ = 0x48, *out++ = reg;
            std::memcpy(out, &value, 8);
            out += 8;
        };
        load(0xb9, dll), load(0xba, name), load(0xb8, &missing);
        *out++ = 0xff, *out++ = 0xe0;
        return at;
    }
    void seal() {
        if (code) mprotect(code, page, PROT_READ | PROT_EXEC);
    }
};

struct Exports {
    std::mutex lock;
    std::unordered_map<std::string_view, void*> table;
    Exports() {
        for (auto part : {win32Exports(), fileExports(), crtExports(), stdioExports(), exceptionExports(), streamExports()})
            for (auto& entry : part) table.emplace(entry.name, entry.address);
    }
};
Exports& exports() {
    static auto& all = *new Exports;
    return all;
}

template <class T> T* at(const Module& module, uint64_t address) { return reinterpret_cast<T*>(module.image.base + address); }

void bind(Module& module, const Headers& headers) {
    Traps traps;
    auto directory = [&](int index) { return headers.directories[index].address; };
    auto each = [&](uint32_t dll, uint32_t names, uint32_t addresses, bool trap) {
        auto from = at<uint64_t>(module, names);
        auto to = at<void*>(module, addresses);
        for (; *from; ++from, ++to) {
            const char *library = at<char>(module, dll), *name;
            void* found;
            if (*from >> 63) { // By number, which we call "some.dll#7".
                auto& numbered = module.numbered.emplace_front(library + ("#" + std::to_string(*from & 0xffff)));
                name = numbered.c_str() + std::strlen(library);
                found = standIn(numbered.c_str());
            } else found = standIn(name = at<char>(module, *from + 2));
            if (found) *to = found;
            else if (trap) {
                *to = traps.add(library, name);
                trace("%s wants %s!%s", module.name.c_str(), library, name);
            }
        }
    };
    if (directory(importTable))
        for (auto i = at<ImportDescriptor>(module, directory(importTable)); i->dll; ++i)
            each(i->dll, i->names ? i->names : i->addresses, i->addresses, true);
    // What nobody provides stays with the DLL's own delay-load helper, which reports it in a way the DLL can handle.
    if (directory(delayTable))
        for (auto i = at<DelayDescriptor>(module, directory(delayTable)); i->dll; ++i)
            if (i->relative & 1) each(i->dll, i->names, i->addresses, false);
    traps.seal();
}

// ---- Mapping
struct File {
    const uint8_t* data = nullptr;
    size_t size = 0;
    int descriptor = -1;
    explicit File(const char* path) {
        descriptor = open(path, O_RDONLY | O_CLOEXEC);
        struct stat info;
        if (descriptor < 0 || fstat(descriptor, &info) || !info.st_size) return;
        auto view = mmap(nullptr, info.st_size, PROT_READ, MAP_PRIVATE, descriptor, 0);
        if (view != MAP_FAILED) data = static_cast<uint8_t*>(view), size = info.st_size;
    }
    ~File() {
        if (data) munmap(const_cast<uint8_t*>(data), size);
        if (descriptor >= 0) close(descriptor);
    }
    File(const File&) = delete;
};

bool within(uint64_t offset, uint64_t length, uint64_t size) { return offset <= size && length <= size - offset; }

bool relocate(const Module& module, const Headers& headers) {
    auto [start, size] = headers.directories[relocationTable];
    const uint64_t delta = uint64_t(module.image.base) - headers.imageBase;
    for (uint32_t offset = 0; offset + 8 <= size;) {
        auto block = at<uint32_t>(module, start + offset); // Page, size, then 16-bit entries.
        if (block[1] < 8 || block[1] > size - offset) return false;
        auto entries = reinterpret_cast<uint16_t*>(block + 2);
        for (uint32_t i = 0; i < (block[1] - 8) / 2; ++i) {
            if (!(entries[i] >> 12)) continue; // Padding.
            uint64_t target = block[0] + (entries[i] & 0xfff);
            if (entries[i] >> 12 != 10 || !within(target, 8, headers.imageSize)) return false;
            uint64_t value;
            std::memcpy(&value, module.image.base + target, 8);
            value += delta;
            std::memcpy(module.image.base + target, &value, 8);
        }
        offset += block[1];
    }
    return size != 0;
}

// Places the image and binds it. Returns why not, or null.
const char* map(Module& module) {
    File file(module.path.c_str());
    if (!file.data) return "cannot be read";
    uint32_t start = 0;
    if (file.size >= 64) std::memcpy(&start, file.data + 60, 4);
    Headers headers;
    if (file.size < 64 || file.data[0] != 'M' || file.data[1] != 'Z' || !within(start, sizeof headers, file.size)) return "is not a DLL";
    std::memcpy(&headers, file.data + start, sizeof headers);
    if (headers.signature != 0x4550 || headers.machine != 0x8664 || headers.magic != 0x20b || headers.directoryCount != 16)
        return "is not a 64-bit x86 DLL";
    const uint64_t table = start + 24ull + headers.optionalSize;
    const size_t size = headers.imageSize;
    if (!within(table, headers.sections * sizeof(Section), file.size) || !within(0, headers.headerSize, std::min(file.size, size)) ||
        headers.entry >= size || headers.sectionAlignment < page)
        return "has a damaged header";
    std::vector<Section> sections(headers.sections);
    std::memcpy(sections.data(), file.data + table, sections.size() * sizeof(Section));
    const Section* largest = nullptr;
    for (auto& section : sections) {
        section.fileSize = std::min(section.fileSize, section.size);
        if (!within(section.address, section.size, size) || !within(section.fileOffset, section.fileSize, file.size))
            return "is cut short or damaged";
        if (!largest || section.fileSize > largest->fileSize) largest = &section;
    }
    for (int i = 0; i < 16; ++i) // The fifth is the signature, which stays in the file.
        if (i != 4 && !within(headers.directories[i].address, headers.directories[i].size, size)) return "has a damaged directory";

    // Sections are aligned to 4096 bytes in memory but only to 512 in the file, so most cannot be mapped. The image
    // therefore starts inside a page, at the offset that lets the largest section (XeSS: 70 MB of 78) stay in the file.
    // shortcut: data that asks for more than 512-byte alignment loses it; copy the whole image if a DLL ever does.
    size_t shift = largest ? (largest->fileOffset - largest->address) & (page - 1) : 0;
    if (shift % 512) shift = 0;
    const size_t span = (shift + size + page - 1) & ~(page - 1);
    auto memory = mmap(nullptr, span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) return "does not fit in memory";
    auto pages = static_cast<uint8_t*>(memory);
    auto fail = [&](const char* reason) {
#ifdef __SANITIZE_ADDRESS__
        if (module.image.base) __lsan_unregister_root_region(memory, span);
#endif
        munmap(memory, span);
        return reason;
    };
    auto base = pages + shift;
    std::vector<uint8_t> protection(span / page, 0);
    auto protect = [&](size_t from, size_t length, int bits) { // Neighbours that share a page get the sum of both.
        if (!length) return;
        for (auto p = (shift + from) / page; p <= (shift + from + length - 1) / page; ++p) protection[p] |= bits;
    };
    std::memcpy(base, file.data, headers.headerSize);
    protect(0, headers.headerSize, PROT_READ);
    for (auto& section : sections) {
        auto to = base + section.address, end = to + section.fileSize;
        auto from = file.data + section.fileOffset;
        // Whole pages come from the file, the rest is copied.
        auto first = reinterpret_cast<uint8_t*>((uintptr_t(to) + page - 1) & ~(page - 1));
        auto last = reinterpret_cast<uint8_t*>(uintptr_t(end) & ~(page - 1));
        if (first < last && !((section.fileOffset + (first - to)) & (page - 1))) {
            if (mmap(first, last - first, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, file.descriptor,
                     section.fileOffset + (first - to)) == MAP_FAILED)
                return fail("cannot be mapped");
            std::memcpy(to, from, first - to);
            std::memcpy(last, from + (last - to), end - last);
        } else {
            std::memcpy(to, from, section.fileSize);
        }
        protect(section.address, section.size,
                (section.flags >> 30 & 1 ? PROT_READ : 0) | (section.flags >> 31 ? PROT_READ | PROT_WRITE : 0) |
                    (section.flags >> 29 & 1 ? PROT_READ | PROT_EXEC : 0));
    }
    module.image.base = base;
    module.image.size = size;
#ifdef __SANITIZE_ADDRESS__
    __lsan_register_root_region(pages, span); // Else what only the DLL's data points to counts as leaked.
#endif
    if (!relocate(module, headers)) return fail("cannot be moved to a free address");
    if (auto [where, length] = headers.directories[exceptionTable]; where)
        module.image.functions = {at<RuntimeFunction>(module, where), length / sizeof(RuntimeFunction)};
    if (headers.entry) module.entry = reinterpret_cast<DllMain>(base + headers.entry);
    bind(module, headers);
    if (auto where = headers.directories[tlsTable].address) {
        auto tls = at<TlsDirectory>(module, where); // Holds addresses, relocated by now.
        module.tlsTemplate = {reinterpret_cast<uint8_t*>(tls->begin), tls->end - tls->begin};
        module.tlsSize = tls->end - tls->begin + tls->zeros;
        module.tlsCallbacks = reinterpret_cast<const DllMain*>(tls->callbacks);
        *reinterpret_cast<uint32_t*>(tls->index) = uint32_t(moduleCount); // Only load() adds modules, one at a time.
    }
    for (size_t from = 0, to; from < protection.size(); from = to) {
        for (to = from + 1; to < protection.size() && protection[to] == protection[from];) ++to;
        if (mprotect(pages + from * page, (to - from) * page, protection[from])) return fail("cannot be made executable");
    }
    return nullptr;
}
} // namespace

std::span<Module* const> modules() { return {moduleList, moduleCount.load(std::memory_order_acquire)}; }

Module* moduleAt(uintptr_t address) {
    for (auto module : modules())
        if (address - uintptr_t(module->image.base) < module->image.size) return module;
    return nullptr;
}

const uint8_t* resources(const Module& module) {
    auto address = at<Headers>(module, *at<uint32_t>(module, 60))->directories[resourceTable].address;
    return address ? module.image.base + address : nullptr;
}

const Image* imageAt(uintptr_t address) {
    auto module = moduleAt(address);
    return module ? &module->image : nullptr;
}

bool tracing() {
    static const bool on = [] { auto v = std::getenv("SOTR_XESS_TRACE"); return v && !std::strcmp(v, "1"); }();
    return on;
}

void trace(const char* format, ...) {
    if (!tracing()) return;
    char line[1024];
    va_list arguments;
    va_start(arguments, format);
    std::vsnprintf(line, sizeof line, format, arguments);
    va_end(arguments);
    std::fprintf(stderr, "[SOTR] XeSS: %s\n", line);
}

void provide(std::span<const Export> more) {
    auto& all = exports();
    std::lock_guard lock(all.lock);
    for (auto& entry : more) all.table.insert_or_assign(entry.name, entry.address);
}

void* standIn(const char* name) {
    auto& all = exports();
    std::lock_guard lock(all.lock);
    auto found = all.table.find(name);
    return found == all.table.end() ? nullptr : found->second;
}

void enterThread() {
    const auto here = uintptr_t(__builtin_frame_address(0));
    if (self) [[likely]] {
        // On a fiber's stack the bounds mean nothing. Without a lower one, DLL code does not probe for guard pages.
        if (here >= self->stackBase || here < self->stackLimit) [[unlikely]] self->stackBase = ~uintptr_t(15), self->stackLimit = 0;
        return;
    }
    alignas(page) static uint8_t process[page]; // The process block. Zeros say: no debugger.
    auto thread = new Thread{};
    pthread_attr_t attributes;
    void* stack = nullptr;
    size_t size = 0;
    if (!pthread_getattr_np(pthread_self(), &attributes)) {
        pthread_attr_getstack(&attributes, &stack, &size);
        pthread_attr_destroy(&attributes);
    }
    thread->stackLimit = uintptr_t(stack);
    thread->stackBase = stack ? uintptr_t(stack) + size : ~uintptr_t(15);
    thread->self = thread;
    thread->processId = getpid();
    thread->threadId = gettid();
    thread->tls = thread->slots;
    thread->process = process;
    std::span<Module* const> present;
    {
        std::lock_guard lock(registry);
        present = modules();
        for (size_t i = 0; i < present.size(); ++i) thread->slots[i] = threadData(*present[i]);
        threads.push_back(thread);
    }
    syscall(SYS_arch_prctl, ARCH_SET_GS, thread);
    self = thread;
    threadEnd.armed = true;
    tellModules(present, 2);
}

uint32_t& lastError() {
    enterThread();
    return self->lastError;
}

Module* load(const char* path, uint32_t copy) {
    std::lock_guard lock(loading);
    auto refuse = [&](const char* reason, uint32_t error) {
        std::fprintf(stderr, "[SOTR] XeSS: %s %s\n", path, reason);
        lastError() = error;
        return nullptr;
    };
    // Only the first time: a new thread starts with the value of the thread that made it, so later ones can have ours.
    static const bool taken = [] {
        unsigned long value = 0;
        return !self && (syscall(SYS_arch_prctl, ARCH_GET_GS, &value) || value);
    }();
    if (taken) {
        std::fprintf(stderr, "[SOTR] XeSS: something else in this process uses the GS register\n");
        return nullptr;
    }
    char resolved[PATH_MAX];
    if (!realpath(path, resolved)) return refuse("does not exist", 126); // ERROR_MOD_NOT_FOUND
    for (auto module : modules())
        if (module->path == resolved && module->copy == copy) return module->state == Module::failed ? nullptr : module;
    if (moduleCount == maxModules) return refuse("is one DLL too many", 1114);
    auto module = new Module;
    module->path = resolved;
    module->copy = copy;
    module->name = module->path.substr(module->path.rfind('/') + 1);
    std::ranges::transform(module->name, module->name.begin(), [](unsigned char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; });
    if (auto reason = map(*module)) {
        delete module;
        return refuse(reason, 193); // ERROR_BAD_EXE_FORMAT
    }
    enterThread();
    {
        // Threads that already run get their copy of the thread data now, as on Windows.
        std::lock_guard lock(registry);
        const size_t index = moduleCount;
        for (auto thread : threads) thread->slots[index] = threadData(*module);
        moduleList[index] = module;
        moduleCount.store(index + 1, std::memory_order_release);
    }
    struct Start {
        Module& module;
        bool accepted;
    } start{*module, false};
    guarded(
        [](void* p) {
            auto& [module, accepted] = *static_cast<Start*>(p);
            for (auto callback = module.tlsCallbacks; callback && *callback; ++callback) (*callback)(module.image.base, 1, nullptr);
            accepted = !module.entry || module.entry(module.image.base, 1, nullptr);
        },
        &start);
    module->state = start.accepted ? Module::ready : Module::failed;
    if (!start.accepted) return refuse("refused to start", 1114); // ERROR_DLL_INIT_FAILED
    trace("%s is at %p", resolved, static_cast<void*>(module->image.base));
    return module;
}

void* symbol(Module* module, const char* name) {
    auto headers = at<Headers>(*module, *at<uint32_t>(*module, 60));
    auto [start, size] = headers->directories[exportTable];
    if (!start) return nullptr;
    // Linkers put the table anywhere, also at odd addresses.
    auto read = [&]<class T>(T, uint64_t where) {
        T value;
        std::memcpy(&value, module->image.base + where, sizeof value);
        return value;
    };
    const auto directory = read(ExportDirectory{}, start);
    uint32_t first = 0, last = directory.nameCount; // The names are sorted, by the format's rules.
    while (first < last) {
        const uint32_t middle = (first + last) / 2;
        if (std::strcmp(at<char>(*module, read(0u, directory.names + 4ull * middle)), name) < 0) first = middle + 1;
        else last = middle;
    }
    if (first == directory.nameCount || std::strcmp(at<char>(*module, read(0u, directory.names + 4ull * first)), name)) return nullptr;
    const auto address = read(0u, directory.functions + 4ull * read(uint16_t(0), directory.ordinals + 2ull * first));
    // An address inside the directory names another DLL's function. XeSS has none.
    return !address || address - start < size ? nullptr : at<void>(*module, address);
}
} // namespace sotr::host
