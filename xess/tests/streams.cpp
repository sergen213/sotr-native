#include "../exceptions.hpp"
#include "check.hpp"
#include "streams_test.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

thread_local std::string trace;
thread_local int live = 0;
thread_local bool inside = false; // In a DLL.
std::atomic<int> allocations = 0;
extern "C" {
MSABI void testNote(const char* what, int number) { trace += std::string(what) + ' ' + std::to_string(number) + '\n'; }
MSABI void testLive(int change) { live += change; }
MSABI int testUncaught() { return inside ? host::uncaughtException() : std::uncaught_exceptions() > 0; }
MSABI void* testAllocate(size_t size) { return ++allocations, std::malloc(size); }
MSABI void testFree(void* p) { p ? --allocations, std::free(p) : void(); }
[[gnu::weak]] void __lsan_disable();
[[gnu::weak]] void __lsan_enable();
void streamScenario(int);
extern const int streamScenarioCount;
}
namespace {
void threads() {
    alignas(16) uint8_t mutex[80], recursive[80], condition[72];
    auto init = windows<void MSABI(void*, int)>("_Mtx_init_in_situ");
    auto lock = windows<int MSABI(void*)>("_Mtx_lock"), tryLock = windows<int MSABI(void*)>("_Mtx_trylock"), unlock = windows<int MSABI(void*)>("_Mtx_unlock");
    auto owns = windows<int MSABI(void*)>("_Mtx_current_owns");
    auto wait = windows<int MSABI(void*, void*)>("_Cnd_wait");
    auto wake = windows<int MSABI(void*)>("_Cnd_broadcast");
    init(mutex, 2);       // std::mutex
    init(recursive, 258); // std::recursive_mutex
    windows<void MSABI(void*)>("_Cnd_init_in_situ")(condition);
    CHECK(!lock(mutex) && owns(mutex) && lock(mutex) == 3 && tryLock(mutex) == 3); // Busy: locked by this thread.
    CHECK(!lock(recursive) && !lock(recursive) && !unlock(recursive) && owns(recursive) && !unlock(recursive) && !owns(recursive));
    std::thread([&] { CHECK(!owns(mutex) && tryLock(mutex) == 3); }).join();
    unlock(mutex);

    int count = 0, turn = 0;
    std::vector<std::thread> all;
    for (int i = 0; i < 4; i++)
        all.emplace_back([&, i] {
            for (int n = 0; n < 20000; n++) lock(mutex), count++, unlock(mutex);
            lock(mutex);
            while (turn != i) wait(condition, mutex);
            CHECK(owns(mutex));
            turn++;
            wake(condition);
            unlock(mutex);
        });
    for (auto& thread : all) thread.join();
    CHECK(count == 80000 && turn == 4);

    struct {
        int64_t seconds;
        int32_t nanoseconds;
    } until;
    const int64_t ticks = windows<int64_t MSABI()>("_Xtime_get_ticks")() + 200000; // 20 ms
    until = {ticks / 10000000, int32_t(ticks % 10000000 * 100)};
    lock(mutex);
    CHECK(windows<int MSABI(void*, void*, void*)>("_Cnd_timedwait")(condition, mutex, &until) == 2 && owns(mutex));
    CHECK(windows<int64_t MSABI()>("_Xtime_get_ticks")() >= ticks);
    unlock(mutex);
    windows<void MSABI(void*)>("_Thrd_sleep")(&until); // Already past.
}

// A thread of the DLL's runtime, joined, that tells two waiters about its end.
void threadEnd() {
    alignas(16) static uint8_t mutex[80], condition[72];
    static int ready = 0, cancelled = 0;
    windows<void MSABI(void*, int)>("_Mtx_init_in_situ")(mutex, 2);
    windows<void MSABI(void*)>("_Cnd_init_in_situ")(condition);
    struct {
        void* handle;
        uint32_t id;
    } thread{};
    thread.handle = windows<void* MSABI(void*, uint32_t, uint32_t MSABI (*)(void*), void*, uint32_t, uint32_t*)>("_beginthreadex")(
        nullptr, 0, [](void*) MSABI -> uint32_t {
            auto atExit = windows<void MSABI(void*, void*, int*)>("_Cnd_register_at_thread_exit");
            windows<int MSABI(void*)>("_Mtx_lock")(mutex);
            atExit(condition, mutex, &ready);
            int other;
            atExit(condition, &other, &cancelled);
            windows<void MSABI(void*)>("_Cnd_unregister_at_thread_exit")(&other);
            windows<void MSABI()>("_Cnd_do_broadcast_at_thread_exit")(); // Unlocks as well.
            return windows<uint32_t MSABI()>("_Thrd_id")();
        }, nullptr, 0, &thread.id);
    CHECK(thread.handle);
    windows<int MSABI(void*)>("_Mtx_lock")(mutex);
    while (!ready) windows<int MSABI(void*, void*)>("_Cnd_wait")(condition, mutex);
    windows<int MSABI(void*)>("_Mtx_unlock")(mutex);
    int result = 0;
    CHECK(!windows<int MSABI(decltype(thread), int*)>("_Thrd_join")(thread, &result));
    CHECK(uint32_t(result) == thread.id && !cancelled && thread.id != windows<uint32_t MSABI()>("_Thrd_id")());
}

struct Chore {
    void* work;
    void MSABI (*function)(void*);
    void* data;
};
void tasks() {
    auto schedule = windows<int MSABI(Chore*)>("?_Schedule_chore@details@Concurrency@@YAHPEAU_Threadpool_chore@12@@Z");
    auto release = windows<void MSABI(Chore*)>("?_Release_chore@details@Concurrency@@YAXPEAU_Threadpool_chore@12@@Z");
    // Every piece of work waits for all the others: they must run at the same time.
    static std::atomic<int> arrived = 0, done = 0;
    constexpr int many = 20;
    std::vector<Chore> chores(many);
    for (auto& chore : chores) {
        chore = {nullptr, [](void* p) MSABI {
                     host::lastError() = 5; // Works only on a thread that entered.
                     arrived++;
                     while (arrived < many) std::this_thread::yield();
                     *static_cast<int*>(p) = 1;
                     done++;
                 }, new int(0)};
        CHECK(!schedule(&chore) && chore.work);
    }
    while (done < many) std::this_thread::yield();
    for (auto& chore : chores) {
        CHECK(*static_cast<int*>(chore.data) == 1);
        delete static_cast<int*>(chore.data);
        release(&chore);
        CHECK(!chore.work);
    }
}
// Runs a function of the DLL and hands back what it noted. Nothing may be left over.
std::string traceOf(host::Module* module, const char* name, int argument = 0) {
    auto function = reinterpret_cast<void MSABI (*)(int)>(host::symbol(module, name));
    CHECK(function);
    auto body = [&] { function(argument); };
    if (!host::guarded([](void* p) { (*static_cast<decltype(body)*>(p))(); }, &body)) trace += "escaped\n";
    if (live) trace += std::to_string(std::exchange(live, 0)) + " objects left\n";
    return std::exchange(trace, {});
}
void expect(const std::string& got, const std::string& expected, const char* name, int number = 0) {
    if (got == expected) return;
    std::printf("%s %d\n--- expected\n%s--- got\n%s", name, number, expected.c_str(), got.c_str());
    std::exit(1);
}

void inDll(host::Module* module, const std::vector<std::string>& expected) {
    for (int i = 0; i < streamScenarioCount; i++) expect(traceOf(module, "streamScenario", i), expected[i], "scenario", i);
    // The facet that use_facet() makes stays until the DLL goes.
    static const std::string locale = "C 0\nmissing 1\nmade 42\nkept 1\nown 1\nothers 1\nab1z@  113\nAB1Z@  81\nAB1Z@  229\nwide@  0\nkinds 31\ncategory 2\n"
                                      "noconv 1\nwide 1\nnarrow 1\nderived 1\ntrue 1\nfalse 83\ntext 0\n 0\n";
    std::string first = traceOf(module, "locales");
    if (first.ends_with("1 objects left\n")) first.resize(first.size() - 15);
    expect(first, locale, "locales");
    expect(traceOf(module, "helpers"), "+ 1\n- 1\ntoo long 0\nlength_error 1\ntoo long 0\n+ 1\n- 1\ntoo far 0\nout_of_range 1\ntoo far 0\n"
           "+ 1\n- 1\nno number 0\ninvalid_argument 1\nno number 0\n+ 1\n- 1\nbad allocation 0\nbad_alloc 1\nbad allocation 0\n"
           "+ 1\n- 1\nbad function call 0\nbad_function_call 1\nbad function call 0\n"
           "+ 1\n- 1\nregex_error(error_escape) 2\nregex_error 1\nregex_error(error_escape) 0\n"
           "+ 1\n- 1\npromise already satisfied 3\nfuture_error 1\npromise already satisfied 0\n"
           "+ 1\n- 1\ndevice or resource busy: device or resource busy 16\nsystem_error 1\ndevice or resource busy: device or resource busy 0\n"
           "+ 1\n- 1\nresource deadlock would occur: resource deadlock would occur 36\nsystem_error 1\n"
           "resource deadlock would occur: resource deadlock would occur 0\n"
           "generic 3\nno such file or directory 0\ntimed out 13\nequivalent 15\n"
           "ios_base::badbit set: iostream stream error 1\niostream 5\niostream stream error 0\nkept 1\noperation would block 109\n", "helpers");
    expect(traceOf(module, "tasks"), "+ 1\n- 1\n+ 2\n- 2\n+ 3\n- 3\nfrom a task 3\n+ 3\n- 3\nfrom a task 3\n", "tasks");

    if (__lsan_disable) __lsan_disable(); // The abandoned frames keep what they own.
    expect(traceOf(module, "givesUp"), "escaped\n1 objects left\n", "givesUp");
    if (__lsan_enable) __lsan_enable();

    expect(traceOf(module, "roundTrip"), "written 1\nread 1\nend 3\n-50 0; -49 0.25; -46 0.5 0\n", "roundTrip");
    std::remove("streams_round_trip.txt");

    int output[2];
    CHECK(!pipe(output));
    const int before = dup(2);
    dup2(output[1], 2);
    const std::string pointers = traceOf(module, "pointersAndErrors");
    dup2(before, 2);
    close(before), close(output[1]);
    char text[64]{};
    CHECK(read(output[0], text, 63) == 11 || !std::strcmp(text, "from 1 DLL\n")); // Unbuffered: maybe not in one piece.
    close(output[0]);
    expect(pointers, "0000000ABCDEF012 0000000000000000 0\n", "pointers");
}

void files(const std::string& folder) {
    auto open = windows<void* MSABI(const char*, int, int)>("?_Fiopen@std@@YAPEAU_iobuf@@PEBDHH@Z");
    auto openWide = windows<void* MSABI(const char16_t*, int, int)>("?_Fiopen@std@@YAPEAU_iobuf@@PEB_WHH@Z");
    auto write = windows<size_t MSABI(const void*, size_t, size_t, void*)>("fwrite");
    auto read = windows<size_t MSABI(void*, size_t, size_t, void*)>("fread");
    auto close = windows<int MSABI(void*)>("fclose");
    const std::string path = folder + "/streams_test_\u00e9.txt";
    enum { in = 1, out = 2, ate = 4, app = 8, trunc = 16, binary = 32, fresh = 128 };
    std::remove(path.c_str());
    CHECK(!open(path.c_str(), in | binary, 64) && !open(path.c_str(), 0, 64) && !open(path.c_str(), in | trunc, 64));
    void* file = open(path.c_str(), out | binary, 64);
    CHECK(file && write("hello", 1, 5, file) == 5 && !close(file));
    CHECK(!open(path.c_str(), out | fresh, 64));
    file = openWide(host::widen(path).c_str(), app | binary, 64);
    CHECK(file && write(" and", 1, 4, file) == 4 && !close(file));
    file = open(path.c_str(), in | out | ate | binary, 64);
    CHECK(file && write(" more", 1, 5, file) == 5 && !close(file));
    char text[32]{};
    file = open(path.c_str(), in | binary, 64);
    CHECK(file && read(text, 1, 31, file) == 14 && !std::strcmp(text, "hello and more") && !close(file));
    std::remove(path.c_str());
}

// Every function and object that the three DLLs want from msvcp140 is there.
void complete(const char* list) {
    std::FILE* file = std::fopen(list, "r");
    CHECK(file);
    char name[512];
    int count = 0;
    while (std::fscanf(file, " %511[^\n]", name) == 1) { // Two lines of heading, then a name in each.
        name[std::strcspn(name, " ")] = 0;
        if (!std::strcmp(name, "LIBRARY") || !std::strcmp(name, "EXPORTS")) continue;
        CHECK((host::standIn(name) || !std::printf("no %s\n", name)));
        count++;
    }
    std::fclose(file);
    CHECK(count == 149);
}
} // namespace

int main(int count, char** arguments) {
    threads();
    threadEnd();
    tasks();
    CHECK(count > 1);
    complete(arguments[1]);
    files(".");
    if (count < 3) return 77; // No compiler for the test DLLs.
#define PROVIDED(name) {#name, reinterpret_cast<void*>(&name)}
    const host::Export mine[]{PROVIDED(testNote), PROVIDED(testLive), PROVIDED(testUncaught), PROVIDED(testAllocate), PROVIDED(testFree)};
    host::provide(mine);
    std::vector<std::string> expected;
    for (int i = 0; i < streamScenarioCount; i++) {
        streamScenario(i);
        CHECK(!live);
        expected.push_back(std::exchange(trace, {}));
    }
    inside = true;
    for (int n = 2; n < count; n++) {
        auto module = host::load(arguments[n]);
        CHECK(module);
        inDll(module, expected);
        allocations = 0;
        const size_t used = mallinfo2().uordblks;
        for (int i = 0; i < 20; i++) inDll(module, expected);
        // Each round the DLL frees two long error messages that came from here.
        CHECK(mallinfo2().uordblks <= used + 8192 && allocations == -40);
        std::vector<std::thread> all;
        for (int i = 0; i < 8; i++)
            all.emplace_back([&] {
                inside = true;
                for (int r = 0; r < 20; r++)
                    for (int s = 0; s < streamScenarioCount; s++) expect(traceOf(module, "streamScenario", s), expected[s], "threaded", s);
            });
        for (auto& thread : all) thread.join();
        const auto start = std::chrono::steady_clock::now();
        traceOf(module, "benchmark", 100000);
        std::printf("%s: %.2f us per stream with a text, a number and a character\n", module->name.c_str(),
                    std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count() / 100000);
    }
    std::puts("ok");
}
