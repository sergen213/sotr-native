// The loader, with a small DLL of our own.
#include "check.hpp"

#include <algorithm>
#include <chrono>
#include <clocale>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <malloc.h>
#include <thread>
#include <vector>

namespace {
namespace fs = std::filesystem;
using Int = int MSABI();
using IntInt = int MSABI(int);
template <class F> F* get(host::Module* module, const char* name) {
    auto found = host::symbol(module, name);
    CHECK(found);
    return reinterpret_cast<F*>(found);
}

MSABI int twice(int x) { return 2 * x; }
MSABI int plusOne(int x) { return x + 1; }
MSABI int thousand(int) { return 1000; }
// Uses up every register that Linux lets a function change, then calls back into the DLL.
MSABI int clobber(IntInt* callback) {
    asm volatile("stc; mov $-1, %%rsi; mov %%rsi, %%rdi; mov %%rsi, %%rax; mov %%rsi, %%rcx; mov %%rsi, %%rdx; mov %%rsi, %%r8; mov %%rsi, %%r9;"
                 "mov %%rsi, %%r10; mov %%rsi, %%r11;"
                 ".irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15\n pcmpeqd %%xmm\\n, %%xmm\\n\n .endr" ::
                     : "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "cc", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6",
                       "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
    return host::call(-1, callback, 5);
}

void provideAll() {
    static const host::Export mine[] = {{"provided", reinterpret_cast<void*>(&twice)}, {"delayed", reinterpret_cast<void*>(&plusOne)},
                                        {"now.dll#7", reinterpret_cast<void*>(&thousand)}, {"clobber", reinterpret_cast<void*>(&clobber)}};
    host::provide(mine);
}

// Everything about the process that the game relies on and a hosted DLL has no business with.
struct Surroundings {
    struct sigaction handlers[NSIG]{};
    sigset_t blocked;
    std::string locale = std::setlocale(LC_ALL, nullptr);
    fs::path folder = fs::current_path();
    host::FloatState floats;
    Surroundings() {
        for (int i = 1; i < NSIG; ++i) sigaction(i, nullptr, &handlers[i]);
        pthread_sigmask(SIG_SETMASK, nullptr, &blocked);
    }
    bool operator==(const Surroundings& other) const {
        for (int i = 1; i < NSIG; ++i)
            if (handlers[i].sa_handler != other.handlers[i].sa_handler || handlers[i].sa_flags != other.handlers[i].sa_flags) return false;
        for (int i = 1; i < NSIG; ++i)
            if (sigismember(&blocked, i) != sigismember(&other.blocked, i)) return false;
        return locale == other.locale && folder == other.folder && (floats.vector & 0xffc0) == (other.floats.vector & 0xffc0) && // Not the marks of past operations.
                floats.x87 == other.floats.x87;
    }
};

host::Module* loading(const char* path) {
    // A thread that exists before the DLL is loaded has its thread data too, as on Windows.
    std::atomic<int> step = 0;
    int early = 0;
    Int* thread = nullptr;
    std::thread before([&] {
        host::enterThread();
        step = 1, step.notify_all();
        step.wait(1);
        early = host::call(-1, thread);
    });
    step.wait(0);
    auto module = host::load(path);
    CHECK(module && host::load(path) == module);
    const auto second = host::load(path, 1);
    CHECK(second && second != module && host::load(path, 1) == second && host::load(path) == module);
    // The first thing that a thread does, with the GS register it has from this one.
    std::thread([&] { CHECK(host::load(path) == module); }).join();
    thread = get<Int>(module, "thread");
    step = 2, step.notify_all();
    before.join();
    CHECK(early == 41);

    CHECK(!host::symbol(module, "nothing") && !host::symbol(module, ""));
    CHECK(*get<int>(module, "attached") == 1);
    CHECK(host::call(-1, get<Int>(module, "sum")) == 10);
    CHECK(host::call(-1, get<Int>(module, "onStack")) == 1);
    CHECK(host::call(-1, get<IntInt>(module, "import"), 5) == 1016);
    CHECK(host::call(-1, get<IntInt>(module, "delayTrap"), 5) == 105); // Left to the DLL.
    CHECK(host::call(-1, thread) == 41 && host::call(-1, thread) == 42);

    const int seen = *get<int>(module, "threadsSeen"), gone = *get<int>(module, "threadsGone");
    int late = 0;
    std::thread([&] { late = host::call(-1, thread); }).join();
    CHECK(late == 41);
    CHECK(*get<int>(module, "threadsSeen") == seen + 1 && *get<int>(module, "threadsGone") == gone + 1);
    return module;
}

void questions(host::Module* module) {
    const auto code = uintptr_t(host::symbol(module, "onStack")); // Has a stack frame, so it has unwind data.
    auto image = host::imageAt(code);
    CHECK(image && !host::imageAt(uintptr_t(&twice)) && !host::imageAt(uintptr_t(image->base) + image->size));
    const auto offset = uint32_t(code - uintptr_t(image->base));
    auto entry = std::ranges::upper_bound(image->functions, offset, {}, &host::RuntimeFunction::begin);
    CHECK(entry != image->functions.begin() && (--entry)->begin == offset && entry->end > offset && image->base[entry->unwind] % 8 == 1);

    // The same questions, asked from inside.
    auto handle = windows<void* MSABI(const char*)>("GetModuleHandleA");
    auto procedure = windows<void* MSABI(void*, const char*)>("GetProcAddress");
    auto library = windows<void* MSABI(const char*)>("LoadLibraryA");
    CHECK(handle(module->name.c_str()) == image->base && procedure(image->base, "onStack") == reinterpret_cast<void*>(code));
    CHECK(handle("KERNEL32") && procedure(handle("KERNEL32"), "GetLastError") == host::standIn("GetLastError"));
    CHECK(!procedure(handle("kernel32.dll"), "NoSuchFunction") && host::lastError() == 127);
    CHECK(!library("nvapi64.dll") && host::lastError() == 126);
    // A system DLL exists as soon as somebody provides one of the functions that stand for it.
    CHECK(!library("d3d12.dll"));
    const host::Export part[] = {{"D3D12CreateRootSignatureDeserializer", reinterpret_cast<void*>(&twice)}};
    host::provide(part);
    CHECK(library("d3d12.dll") && procedure(handle("D3D12"), part->name) == part->address);
    CHECK(!library("vulkan-1.dll") && library(host::windowsPath(module->path).c_str()) == image->base);

    auto query = windows<size_t MSABI(const void*, uint32_t*, size_t)>("VirtualQuery");
    auto protect = windows<int MSABI(void*, size_t, uint32_t, uint32_t*)>("VirtualProtect");
    uint32_t region[12], before = 0;
    CHECK(query(reinterpret_cast<void*>(code), region, sizeof region) == 48 && region[9] == 0x20); // PAGE_EXECUTE_READ
    auto data = get<int>(module, "attached");
    CHECK(protect(data, 4, 2, &before) && before == 4 && protect(data, 4, before, &before) && before == 2);
    *data = 1;
}

void state(host::Module* module) {
    // A missing function ends the call and nothing else.
    CHECK(host::call(-1, get<IntInt>(module, "trap"), 1) == -1 && host::call(-1, get<IntInt>(module, "trapNumber"), 1) == -1);
    CHECK(host::call(-1, get<Int>(module, "sum")) == 10);

    CHECK(host::call(-1, get<Int>(module, "registers")) == 0);

    // The DLL sees the game's way to round, and the game gets it back whatever the DLL did.
    auto control = [] {
        host::FloatState now;
        return now.vector & 0xffc0;
    };
    host::FloatState usual;
    const uint32_t game = 0xffc0; // Towards zero, and small numbers become zero.
    asm("ldmxcsr %0" : : "m"(game));
    CHECK((host::call(0u, get<uint32_t MSABI()>(module, "floatControl")) & 0xffc0) == game);
    CHECK(host::call(-1, get<Int>(module, "disturb")) == -1 && control() == game);
    host::FloatState after;
    CHECK(after.x87 == usual.x87);
    uint64_t flags;
    asm("pushf; pop %0" : "=r"(flags));
    CHECK(!(flags & 0x400));
}

// Several threads load several copies in different order while others are inside, and all of them end.
void crowd(const char* path, const fs::path& scratch) {
    constexpr int copies = 6, count = 12;
    auto original = host::load(path);
    std::vector<fs::path> files;
    for (int i = 0; i < copies; ++i) {
        files.push_back(scratch / ("copy" + std::to_string(i) + ".dll"));
        fs::copy_file(path, files.back(), fs::copy_options::overwrite_existing);
    }
    host::Module* found[count][copies]{};
    std::vector<std::thread> threads;
    for (int t = 0; t < count; ++t)
        threads.emplace_back([&, t] {
            for (int i = 0; i < copies; ++i) {
                const int which = (i * (t % 2 ? 1 : 5) + t) % copies;
                CHECK(host::call(-1, get<IntInt>(original, "work"), 2000) == 0);
                auto module = found[t][which] = host::load(files[which].c_str());
                CHECK(module && host::call(-1, get<IntInt>(module, "work"), 2000) == 0);
                std::thread([&] { CHECK(host::call(-1, get<Int>(module, "thread")) == 41); }).join();
            }
        });
    for (auto& thread : threads) thread.join();
    for (int i = 0; i < copies; ++i) {
        for (int t = 1; t < count; ++t) CHECK(found[t][i] == found[0][i]);
        CHECK(*get<int>(found[0][i], "attached") == 1 && !*get<int>(found[0][i], "overlaps"));
        CHECK(*get<int>(found[0][i], "threadsSeen") >= count && !*get<int>(found[0][i], "inside"));
        fs::remove(files[i]);
    }
    // One thread more has ended than begun: the one that was there before the DLL.
    CHECK(!*get<int>(original, "overlaps") && *get<int>(original, "threadsGone") == *get<int>(original, "threadsSeen") + 1);

    // Threads that end leave nothing behind.
    auto once = [&] { std::thread([&] { host::call(-1, get<Int>(original, "thread")); }).join(); };
    for (int i = 0; i < 50; ++i) once();
    const auto before = mallinfo2().uordblks;
    for (int i = 0; i < 500; ++i) once();
    CHECK(mallinfo2().uordblks < before + 100'000); // One thread block has 7 KB, so 500 would be 3.5 MB.
}

void refusing(const char* path, const fs::path& scratch) {
    CHECK(!host::load("/nowhere/at/all.dll"));
    std::ifstream in(path, std::ios::binary);
    const std::string all(std::istreambuf_iterator<char>(in), {});
    for (size_t size : {size_t(0), size_t(1), size_t(63), size_t(200), size_t(600), all.size() / 2}) {
        const auto file = scratch / ("cut" + std::to_string(size) + ".dll");
        std::ofstream(file, std::ios::binary) << all.substr(0, size);
        CHECK(!host::load(file.c_str()));
        fs::remove(file);
    }
}

void cost(host::Module* module) {
    auto measure = [](const char* what, auto body) {
        constexpr int rounds = 1'000'000;
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < rounds; ++i) body();
        std::printf("%s: %.1f ns\n", what, std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / rounds);
    };
    measure("enterThread", [] { host::enterThread(); });
    measure("call into a DLL", [function = get<uint32_t MSABI()>(module, "floatControl")] { host::call(0u, function); });
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 500; ++i) std::thread([] {}).join();
    const auto middle = std::chrono::steady_clock::now();
    for (int i = 0; i < 500; ++i) std::thread(host::enterThread).join();
    std::printf("first enterThread of a thread, and its end: %.1f us\n",
                std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - middle - (middle - start)).count() / 500);
}
} // namespace

int main(int count, char** arguments) {
    if (count < 2) return 77; // No compiler for the test DLL.
    const auto scratch = fs::path(arguments[1]).parent_path();
    std::setlocale(LC_ALL, "");
    provideAll();
    {
        const Surroundings before;
        refusing(arguments[1], scratch);
        auto module = loading(arguments[1]);
        questions(module);
        state(module);
        crowd(arguments[1], scratch);
        cost(module);
        CHECK(before == Surroundings());
    }
    std::puts("ok");
}
