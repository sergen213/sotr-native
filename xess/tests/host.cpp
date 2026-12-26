#include "check.hpp"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <thread>

namespace {
template <class F> F* get(host::Module* module, const char* name) {
    auto found = host::symbol(module, name);
    CHECK(found);
    return reinterpret_cast<F*>(found);
}
MSABI int twice(int x) { return 2 * x; }
MSABI int plusOne(int x) { return x + 1; }
using Int = int MSABI();
using IntInt = int MSABI(int);

void loading(const char* path) {
    const host::Export mine[] = {{"provided", reinterpret_cast<void*>(&twice)}, {"delayed", reinterpret_cast<void*>(&plusOne)}};
    host::provide(mine);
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
    thread = get<Int>(module, "thread");
    step = 2, step.notify_all();
    before.join();
    CHECK(early == 41);

    CHECK(!host::symbol(module, "nothing") && !host::symbol(module, ""));
    CHECK(*get<int>(module, "attached") == 1);
    CHECK(host::call(-1, get<Int>(module, "sum")) == 10);
    CHECK(host::call(-1, get<Int>(module, "onStack")) == 1);
    CHECK(host::call(-1, get<IntInt>(module, "import"), 5) == 16);
    CHECK(host::call(-1, get<IntInt>(module, "delayTrap"), 5) == 105); // Left to the DLL.
    CHECK(host::call(-1, thread) == 41 && host::call(-1, thread) == 42);

    const int seen = *get<int>(module, "threadsSeen"), gone = *get<int>(module, "threadsGone");
    int late = 0;
    std::thread([&] { late = host::call(-1, thread); }).join();
    CHECK(late == 41);
    CHECK(*get<int>(module, "threadsSeen") == seen + 1 && *get<int>(module, "threadsGone") == gone + 1);

    // A missing function ends the call and nothing else.
    CHECK(host::call(-1, get<IntInt>(module, "trap"), 1) == -1);
    CHECK(host::call(-1, get<Int>(module, "sum")) == 10);

    const auto code = uintptr_t(host::symbol(module, "onStack")); // Has a stack frame, so it has unwind data.
    auto image = host::imageAt(code);
    CHECK(image && !host::imageAt(uintptr_t(&twice)));
    const auto offset = uint32_t(code - uintptr_t(image->base));
    bool listed = false;
    for (auto& function : image->functions) listed |= offset >= function.begin && offset < function.end;
    CHECK(listed);

    // The same questions, asked from inside.
    auto handle = windows<void* MSABI(const char*)>("GetModuleHandleA");
    auto procedure = windows<void* MSABI(void*, const char*)>("GetProcAddress");
    auto library = windows<void* MSABI(const char*)>("LoadLibraryA");
    CHECK(handle(module->name.c_str()) == image->base && procedure(image->base, "onStack") == reinterpret_cast<void*>(code));
    CHECK(handle("KERNEL32") && procedure(handle("KERNEL32"), "GetLastError") == host::standIn("GetLastError"));
    CHECK(!procedure(handle("kernel32.dll"), "NoSuchFunction") && host::lastError() == 127);
    CHECK(!library("nvapi64.dll") && host::lastError() == 126);
    CHECK(!library("vulkan-1.dll") && library(host::windowsPath(module->path).c_str()) == image->base);

    auto query = windows<size_t MSABI(const void*, uint32_t*, size_t)>("VirtualQuery");
    auto protect = windows<int MSABI(void*, size_t, uint32_t, uint32_t*)>("VirtualProtect");
    uint32_t region[12], before2 = 0;
    CHECK(query(reinterpret_cast<void*>(code), region, sizeof region) == 48 && region[9] == 0x20); // PAGE_EXECUTE_READ
    auto data = get<int>(module, "attached");
    CHECK(protect(data, 4, 2, &before2) && before2 == 4 && protect(data, 4, before2, &before2) && before2 == 2);
    *data = 1;
}

void refusing(const char* path, const std::filesystem::path& scratch) {
    CHECK(!host::load("/nowhere/at/all.dll"));
    std::ifstream in(path, std::ios::binary);
    const std::string all(std::istreambuf_iterator<char>(in), {});
    for (size_t size : {size_t(0), size_t(1), size_t(63), size_t(200), size_t(600), all.size() / 2}) {
        const auto file = scratch / ("cut" + std::to_string(size) + ".dll");
        std::ofstream(file, std::ios::binary) << all.substr(0, size);
        CHECK(!host::load(file.c_str()));
        std::filesystem::remove(file);
    }
}
} // namespace

int main(int count, char** arguments) {
    if (count < 2) return 77; // No compiler for the test DLL.
    refusing(arguments[1], std::filesystem::path(arguments[1]).parent_path());
    loading(arguments[1]);
    std::puts("ok");
}
