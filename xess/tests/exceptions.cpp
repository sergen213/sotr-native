#include "../exceptions.hpp"
#include "../win32.hpp"
#include "exceptions_test.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <malloc.h>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#define CHECK(condition) \
    if (!(condition)) std::printf("line %d: %s\n", __LINE__, #condition), std::exit(1)

using namespace sotr;
thread_local std::string trace;
thread_local int live = 0;
std::atomic<int> allocations = 0;
thread_local bool inDll = false;

extern "C" {
MSABI void testNote(const char* what, int number) { trace += std::string(what) + ' ' + std::to_string(number) + '\n'; }
MSABI void testLive(int change) { live += change; }
MSABI int testUncaught() { return inDll ? host::uncaughtException() : std::uncaught_exceptions() > 0; }
MSABI void* testAllocate(size_t size) { return ++allocations, std::malloc(size); }
MSABI void testFree(void* p) { p ? --allocations, std::free(p) : void(); }
void scenario(int);
extern const int scenarioCount;
}

namespace {
struct Dispatch { // DISPATCHER_CONTEXT, as far as needed.
    uint64_t pc;
    const uint8_t* base;
    const host::RuntimeFunction* function;
    uint64_t frame, targetPc;
    const void *context, *handler;
    const uint32_t* data;
};
using LanguageHandler = int MSABI(void*, uint64_t, void*, Dispatch*);

// clang only writes the tables of __CxxFrameHandler3. This writes the same facts in the compressed format, so
// that every scenario runs on both. It uses each form that a number and a map of addresses can have.
struct Compressor {
    uint8_t *memory = nullptr, *end = nullptr, *to = nullptr;
    const uint8_t* base = nullptr;
    int turn = 0;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> done;

    void number(uint32_t value) {
        int extra = turn++ % 5; // Longer forms than needed are legal.
        while (extra < 4 && value >> (7 * extra + 7)) extra++;
        if (extra == 4)
            *to++ = 15;
        else
            value = value << (extra + 1) | ((1u << extra) - 1);
        for (int i = 0; i < std::min(extra + 1, 4); i++) *to++ = uint8_t(value >> 8 * i);
    }
    void offset(uint32_t value) { std::memcpy(to, &value, 4), to += 4; }
    uint32_t here() const { return uint32_t(to - base); }

    // The function that begins at `start`, one of the catch blocks or the function itself.
    uint32_t compress(uint32_t table, const host::RuntimeFunction& function) {
        auto [known, fresh] = done.try_emplace({table, function.begin});
        if (!fresh) return known->second;
        struct Info {
            uint32_t magic, states, unwindMap, tryCount, tryMap, ipCount, ipMap, unwindHelp, throwSpec, flags;
        } info;
        struct Unwind {
            int next;
            uint32_t action;
        };
        struct Try {
            int low, high, catchHigh, count;
            uint32_t handlers;
        };
        struct Handler {
            uint32_t adjectives, type, object, block, parentFrame;
        };
        struct Ip {
            uint32_t ip;
            int state;
        };
        auto array = [&]<class T>(T, uint32_t where) { return reinterpret_cast<const T*>(base + where); };
        std::memcpy(&info, base + table, sizeof info);
        auto tries = array(Try{}, info.tryMap);
        // A catch block gets states of its own, from 0.
        int first = 0, last = int(info.states) - 1;
        const Handler* self = nullptr;
        for (uint32_t t = 0; t < info.tryCount; t++)
            for (int h = 0; h < tries[t].count; h++)
                if (auto& handler = array(Handler{}, tries[t].handlers)[h]; handler.block == function.begin)
                    self = &handler, first = tries[t].high + 1, last = tries[t].catchHigh;
        auto own = [&](int state) { return state < first ? -1 : state - first; };

        const uint32_t unwindMap = here();
        number(last - first + 1);
        std::vector<uint8_t*> entries;
        for (int s = first; s <= last; s++) {
            auto& entry = array(Unwind{}, info.unwindMap)[s];
            entries.push_back(to);
            const int next = own(entry.next);
            const uint32_t distance = uint32_t(to - (next < 0 ? entries[0] - 1 : entries[next]));
            number(distance << 2 | (entry.action ? 3 : 0));
            if (entry.action) offset(entry.action);
        }
        std::vector<Try> mine;
        for (uint32_t t = 0; t < info.tryCount; t++)
            if (tries[t].low >= first && tries[t].catchHigh <= last) mine.push_back(tries[t]);
        std::vector<uint32_t> handlers;
        for (auto& block : mine) {
            handlers.push_back(here());
            number(block.count);
            for (int h = 0; h < block.count; h++) {
                auto& handler = array(Handler{}, block.handlers)[h];
                *to++ = (handler.adjectives ? 1 : 0) | (handler.type ? 2 : 0) | (handler.object ? 4 : 0);
                if (handler.adjectives) number(handler.adjectives);
                if (handler.type) offset(handler.type);
                if (handler.object) number(handler.object);
                offset(handler.block);
            }
        }
        const uint32_t tryMap = here();
        number(uint32_t(mine.size()));
        for (size_t i = 0; i < mine.size(); i++) {
            number(own(mine[i].low));
            number(own(mine[i].high));
            number(own(mine[i].catchHigh));
            offset(handlers[i]);
        }
        uint32_t ipMap = here();
        std::vector<Ip> ips;
        for (uint32_t i = 0; i < info.ipCount; i++)
            if (auto& ip = array(Ip{}, info.ipMap)[i]; ip.ip >= function.begin && ip.ip < function.end) ips.push_back(ip);
        number(uint32_t(ips.size()));
        for (uint32_t previous = function.begin; auto& ip : ips) {
            number(ip.ip - previous);
            number(own(ip.state) + 1);
            previous = ip.ip;
        }
        const bool separated = turn % 2, optimizer = turn % 3;
        if (separated) { // The parts of a function: another one first.
            const uint32_t parts = here();
            number(2);
            offset(1), offset(tryMap);
            offset(function.begin), offset(ipMap);
            ipMap = parts;
        }
        known->second = here();
        *to++ = (self ? 1 : 0) | separated << 1 | optimizer << 2 | (entries.empty() ? 0 : 8) | (mine.empty() ? 0 : 16) |
                (info.flags & 1) << 5 | (info.flags & 4) << 4;
        if (optimizer) number(99);
        if (!entries.empty()) offset(unwindMap);
        if (!mine.empty()) offset(tryMap);
        offset(ipMap);
        if (self) number(self->parentFrame);
        CHECK(to < end - 4096);
        return known->second;
    }
};
std::map<const uint8_t*, Compressor> compressors;
std::mutex compressorLock;
std::atomic<bool> compressed = false;

MSABI int handler3(void* record, uint64_t frame, void* context, Dispatch* dispatch) {
    static auto* const three = [] {
        for (auto& e : host::exceptionExports())
            if (!std::strcmp(e.name, "__CxxFrameHandler3")) return reinterpret_cast<LanguageHandler*>(e.address);
        std::abort();
    }();
    static auto* const four = reinterpret_cast<LanguageHandler*>(host::standIn("__CxxFrameHandler4"));
    if (!compressed) return three(record, frame, context, dispatch);
    const uint32_t* data = dispatch->data;
    uint32_t table; // The handler does not come back when it catches: nothing here may need a destructor then.
    {
        std::lock_guard lock(compressorLock);
        table = compressors.at(dispatch->base).compress(data[0], *dispatch->function);
    }
    dispatch->data = &table;
    const int answer = four(record, frame, context, dispatch);
    dispatch->data = data;
    return answer;
}

template <class F>
F* get(host::Module* module, const char* name) {
    auto found = host::symbol(module, name);
    if (!found) std::printf("no %s\n", name), std::exit(1);
    return reinterpret_cast<F*>(found);
}
void expect(const char* name, const std::string& expected, int line) {
    if (trace != expected || live) {
        std::printf("line %d, %s%s: %d objects left\n--- expected\n%s--- got\n%s", line, name, compressed ? " (compressed)" : "", live,
                    expected.c_str(), trace.c_str());
        std::exit(1);
    }
    trace.clear();
}

void scenarios(host::Module* module, const std::vector<std::string>& expected) {
    auto run = get<void MSABI(int)>(module, "scenario");
    for (int i = 0; i < scenarioCount; i++) {
        auto body = [&] { run(i); };
        if (!host::guarded([](void* p) { (*static_cast<decltype(body)*>(p))(); }, &body)) trace += "escaped\n";
        expect(("scenario " + std::to_string(i)).c_str(), expected[i], __LINE__);
    }
}

// Runs a function of the DLL and compares its trace and whether it came back.
#define RUN(name, returned, expected, ...)                                                             \
    do {                                                                                               \
        bool finished = false;                                                                         \
        auto body = [&] { get<void MSABI(...)>(module, name)(__VA_ARGS__), finished = true; };          \
        const bool whole = host::guarded([](void* p) { (*static_cast<decltype(body)*>(p))(); }, &body); \
        CHECK(whole == finished && finished == returned);                                              \
        expect(name, expected, __LINE__);                                                              \
    } while (0)

void onlyInDlls(host::Module* module) {
    RUN("structured", true,
        "+ 4660\nfilter 25\nfilter 25\n- 4660\nfirst finally 1\nsecond finally 1\nhandled 4660\n", 0);
    RUN("structured", true, "+ 119\nfilter 25\nresumed 119\n- 119\nfirst finally 0\nsecond finally 0\n", 1);
    RUN("structured", true, "+ 5\n- 5\nhandled 1\n", 2);
    RUN("structured", true, "+ 85\n- 85\nfirst finally 1\nsecond finally 1\nhandled 85\nuncaught 0\n", 3);
    RUN("collides", true, "+ 1\n- 1\nreplacing 0\n+ 2\n- 2\nsecond 2\nuncaught 0\n");
    RUN("foreignInCxx", true, "+ 1\n+ 153\n- 153\n- 1\nhandled 153\n");

    // What nobody catches ends the call. The frames are cleaned up before.
    RUN("escapes", false, "+ 1\n+ 5\n- 5\n- 1\n", 5);
    RUN("escapesText", false, "");
    RUN("escapesFromCatch", false, "+ 1\n- 1\n+ 9\n+ 2\n- 2\n- 9\n");
    RUN("escapesRethrown", false, "+ 1\n- 1\n");
    RUN("leavesNoexcept", false, "+ 4\n- 4\n");
    RUN("throwsNothing", false, "");
    RUN("pure", false, "");
    CHECK(!host::uncaughtException());

    // Mistakes in the middle of an unwind end the call where they happen, with what was destroyed until then.
    const int before = live;
    CHECK(host::call(-1, get<int MSABI()>(module, "leavesDestructor")) == -1);
    CHECK(host::call(-1, get<int MSABI()>(module, "copyFailsInCatch")) == -1);
    live = before, trace.clear();
    RUN("copyFailsInPointer", true, "bad 1\n");

    // Through a stand-in: the exception cannot pass it, and the call around it ends.
    struct Again {
        host::Module* module;
        bool nested, survived;
    } again{module, false, false};
    void (*MSABI back)(void*) = [](void* p) MSABI {
        auto& again = *static_cast<Again*>(p);
        auto escapes = get<int MSABI(int)>(again.module, "escapes");
        if (!again.nested) escapes(3);
        again.survived = host::call(-1, escapes, 3) == -1;
    };
    live = -1; // The frame that called the stand-in is left as it is.
    RUN("callsBack", false, "+ 6\n+ 1\n+ 3\n- 3\n- 1\n", back, &again);
    again.nested = true;
    RUN("callsBack", true, "+ 6\n+ 1\n+ 3\n- 3\n- 1\n- 6\n", back, &again);
    CHECK(again.survived);

    CHECK(!host::call(static_cast<void*>(&again), get<void* MSABI(int)>(module, "currentIs"), 8));
    expect("currentIs", "+ 8\n- 8\n", __LINE__);
    CHECK(host::call(-1, get<int MSABI(int)>(module, "walk"), 9) == 10009);
    CHECK(host::call(-1, get<int MSABI()>(module, "registers")) == 0);
    expect("registers", "+ 3\n- 3\ncaught 3\n", __LINE__);
    CHECK(host::call(-1, get<int MSABI()>(module, "custom")) == 0x42);
    expect("custom", "+ 65\n- 65\ntarget 1\n", __LINE__);

    auto compact = get<int MSABI(int)>(module, "compact");
    struct {
        int which, result;
        const char* trace;
    } cases[]{{0, 100, "- 73\n- 72\n"}, {1, 201, "- 73\n- 72\n"}, {2, 102, "- 73\n- 72\n"}, {3, 300, "- 73\n- 72\n"},
              {4, 1003, "- 73\n- 72\n- 71\n"}, {9, -1, ""}};
    for (auto& c : cases) {
        CHECK(host::call(-2, compact, c.which) == c.result);
        expect("compact", c.trace, __LINE__);
    }
}

// A frame that the processor made, a version 2 table with epilogs, and a stop in the middle of a prolog.
void unwindCodes() {
    alignas(16) uint8_t image[64]{};
    const uint8_t version2[]{2, 8, 5, 0, /**/ 6, 0x16, 0x20, 6, /**/ 8, 0x42, 4, 0x30, 0, 0x1A};
    const uint8_t version1[]{1, 8, 2, 0, /**/ 8, 0x42, 4, 0x30};
    std::memcpy(image + 16, version2, sizeof version2);
    std::memcpy(image + 40, version1, sizeof version1);
    auto unwind = reinterpret_cast<void* MSABI (*)(uint32_t, const uint8_t*, uint64_t, const host::RuntimeFunction*, host::Context*, void**, uint64_t*, void*)>(
        host::standIn("RtlVirtualUnwind"));
    uint64_t stack[16];
    for (int i = 0; i < 16; i++) stack[i] = 100 + i;
    void* data;
    uint64_t frame = 0;
    const host::RuntimeFunction interrupted{0, 64, 16}, plain{0, 64, 40};
    host::Context context{};
    auto start = [&] { context.reg[host::RSP] = uintptr_t(stack), context.reg[host::RBX] = 1; };
    const uint64_t base = uintptr_t(image);
    start();
    CHECK(!unwind(3, image, base + 20, &interrupted, &context, &data, &frame, nullptr));
    // 40 bytes, rbx, an error code, then rip, cs, flags, rsp.
    CHECK(frame == uintptr_t(stack) && context.reg[host::RBX] == 105 && context.rip == 107 && context.reg[host::RSP] == 110);
    start();
    unwind(3, image, base + 20, &plain, &context, &data, &frame, nullptr);
    CHECK(context.reg[host::RBX] == 105 && context.rip == 106 && context.reg[host::RSP] == uintptr_t(stack + 7));
    start();
    unwind(3, image, base + 5, &plain, &context, &data, &frame, nullptr); // Only the push has happened.
    CHECK(context.reg[host::RBX] == 100 && context.rip == 101);
    start();
    unwind(3, image, base, nullptr, &context, &data, &frame, nullptr);
    CHECK(context.reg[host::RBX] == 1 && context.rip == 100);
}

// Without a guarded call the process says what was thrown and stops.
void withoutGuard(host::Module* module) {
    int output[2];
    CHECK(!pipe(output));
    const pid_t child = fork();
    if (!child) {
        dup2(output[1], 2);
        get<void MSABI()>(module, "escapesText")();
        _exit(0);
    }
    close(output[1]);
    std::string text;
    char part[256];
    for (ssize_t n; (n = read(output[0], part, sizeof part)) > 0;) text.append(part, size_t(n));
    close(output[0]);
    int status = 0;
    waitpid(child, &status, 0);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    CHECK(text.find("runtime_error") != std::string::npos && text.find("no such file") != std::string::npos);
}
} // namespace

int main(int count, char** arguments) {
    unwindCodes();
    if (count < 2) return 77; // No compiler for the test DLLs.
#define PROVIDED(name) {#name, reinterpret_cast<void*>(&name)}
    const host::Export mine[]{PROVIDED(testNote), PROVIDED(testLive), PROVIDED(testUncaught), PROVIDED(testAllocate), PROVIDED(testFree),
                              {"__CxxFrameHandler3", reinterpret_cast<void*>(&handler3)}};
    host::provide(mine);

    std::vector<std::string> expected;
    for (int i = 0; i < scenarioCount; i++) {
        scenario(i);
        CHECK(!live);
        expected.push_back(std::exchange(trace, {}));
    }
    inDll = true;
    for (int n = 1; n < count; n++) {
        auto module = host::load(arguments[n]);
        CHECK(module);
        // The compressed tables must lie less than 4 GB above the image.
        uint8_t* memory = nullptr;
        for (int i = 1; i < 256 && !memory; i++) {
            auto wanted = reinterpret_cast<void*>((uintptr_t(module->image.base) + i * 0xFF0000ull) & ~0xFFFFull);
            auto got = mmap(wanted, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (got == wanted) memory = static_cast<uint8_t*>(got);
        }
        CHECK(memory);
        compressors[module->image.base] = {memory, memory + (1 << 20), memory, module->image.base, 0, {}};
        for (bool format : {false, true}) {
            compressed = format;
            scenarios(module, expected);
            onlyInDlls(module);
            const size_t used = mallinfo2().uordblks;
            for (int i = 0; i < 20; i++) scenarios(module, expected);
            CHECK(mallinfo2().uordblks <= used + 4096 && !allocations);
            std::vector<std::thread> threads;
            for (int i = 0; i < 4; i++)
                threads.emplace_back([&] {
                    inDll = true;
                    for (int r = 0; r < 20; r++) scenarios(module, expected);
                });
            for (auto& thread : threads) thread.join();
            const auto start = std::chrono::steady_clock::now();
            CHECK(host::call(-1, get<int MSABI(int)>(module, "benchmark"), 20000) == 10000);
            std::printf("%s, format %d: %.2f us per throw and catch\n", module->name.c_str(), format ? 4 : 3,
                        std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count() / 20000);
        }
        withoutGuard(module);
    }
    std::puts("ok");
}
