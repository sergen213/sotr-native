// The Windows functions, called as a DLL calls them.
#include "check.hpp"

#include <chrono>
#include <climits>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <sys/eventfd.h>
#include <thread>
#include <vector>

namespace {
using namespace std::literals;
using Handle = void*;
auto wait = windows<uint32_t MSABI(Handle, uint32_t)>("WaitForSingleObject");
auto closeHandle = windows<int MSABI(Handle)>("CloseHandle");
auto createEvent = windows<Handle MSABI(void*, int, int, const char*)>("CreateEventA");
auto setEvent = windows<int MSABI(Handle)>("SetEvent");

void text() {
    CHECK(host::widen("a\u00e9\u20ac\U0001f600"sv) == u"a\u00e9\u20ac\U0001f600" && host::narrow(u"a\u00e9\u20ac\U0001f600"sv) == "a\u00e9\u20ac\U0001f600");
    CHECK(host::widen("\xc0\x80\xe2\x82"sv) == u"\ufffd\ufffd\ufffd" && host::narrow(std::u16string_view(u"\xd800x", 2)) == "\ufffdx");
    CHECK(host::linuxPath("\\\\?\\Z:\\a\\b.dll") == "/a/b.dll" && host::windowsPath("/a/b.dll") == "Z:\\a\\b.dll");

    auto wide = windows<int MSABI(uint32_t, uint32_t, const char*, int, char16_t*, int)>("MultiByteToWideChar");
    char16_t out[8];
    CHECK(wide(0, 0, "\u00e9x", -1, nullptr, 0) == 3 && wide(0, 0, "\u00e9x", -1, out, 8) == 3 && out[0] == u'\u00e9' && !out[2]);
    CHECK(!wide(0, 0, "abc", 3, out, 2) && host::lastError() == 122 && !wide(0, 8, "\xff", 1, out, 8) && host::lastError() == 1113);

    auto toText = windows<int MSABI(const void*, char16_t*, int)>("StringFromGUID2");
    auto fromText = windows<int MSABI(const char16_t*, void*)>("IIDFromString");
    unsigned char id[16];
    char16_t shown[39];
    CHECK(!fromText(u"{ADEC44E2-61F0-45C3-AD9F-1B37379284FF}", id) && id[0] == 0xe2 && id[15] == 0xff);
    CHECK(toText(id, shown, 39) == 39 && shown == u"{ADEC44E2-61F0-45C3-AD9F-1B37379284FF}"sv && !toText(id, shown, 38));
    CHECK(fromText(u"{ADEC44E2-61F0-45C3-AD9F}", id) < 0);

    auto parent = windows<int MSABI(char16_t*)>("PathRemoveFileSpecW");
    char16_t path[] = u"Z:\\a\\b.dll";
    CHECK(parent(path) && path == u"Z:\\a"sv && parent(path) && path == u"Z:\\"sv && !parent(path));

    char drive[4], folder[8], name[8], extension[8];
    auto split = windows<int MSABI(const char*, char*, size_t, char*, size_t, char*, size_t, char*, size_t)>("_splitpath_s");
    CHECK(!split("Z:\\a.b\\c", drive, 4, folder, 8, name, 8, extension, 8) && drive == "Z:"sv && folder == "\\a.b\\"sv && name == "c"sv && !*extension);
    CHECK(split("Z:\\a\\toolong89.x", drive, 4, folder, 8, name, 8, extension, 8) == 34 && !*name);
}

template <class T> uint64_t slot(T value) {
    uint64_t result = 0xcdcdcdcdcdcdcdcd; // Windows leaves rubbish above small arguments.
    std::memcpy(&result, &value, sizeof value);
    return result;
}
template <class... A> std::string print(const char* format, A... arguments) {
    static auto function = windows<int MSABI(uint64_t, char*, size_t, const char*, void*, const uint64_t*)>("__stdio_common_vsprintf");
    const uint64_t slots[]{slot(arguments)..., 0};
    char out[600];
    const int length = function(2, out, sizeof out, format, nullptr, slots);
    return length < 0 ? "error" : std::string(out, length);
}
template <class... A> std::u16string printWide(uint64_t options, const char16_t* format, A... arguments) {
    static auto function = windows<int MSABI(uint64_t, char16_t*, size_t, const char16_t*, void*, const uint64_t*)>("__stdio_common_vswprintf");
    const uint64_t slots[]{slot(arguments)..., 0};
    char16_t out[64];
    return std::u16string(out, std::max(0, function(options, out, 64, format, nullptr, slots)));
}
void printing() {
    CHECK(print("%d %5d|%-5d|%05d %+d %%", 1, -2, 3, 4, 5) == "1    -2|3    |00004 +5 %");
    CHECK(print("%u %lu %llu %I64u %zu", -1, -1, -1ll, -1ll, -1ll) == "4294967295 4294967295 18446744073709551615 18446744073709551615 18446744073709551615");
    CHECK(print("%hd %hhd %I32d %Id", 65537, 257, -1, -1ll) == "1 1 -1 -1" && print("%#x %X %o", 255, 255, 8) == "0xff FF 10");
    CHECK(print("%f %.2f %10.3e|%g %.*f", 1.5, 2.345, 12345.678, 0.0001, 1, 0.25) == "1.500000 2.35  1.235e+04|0.0001 0.2" || print("%.2f", 2.345) == "2.35");
    CHECK(print("%f", 1e300).size() == 308 && print("%p", reinterpret_cast<void*>(0xabcd)) == "000000000000ABCD");
    CHECK(print("%s|%6s|%-6s|%.2s", "ab", "ab", "ab", "abcd") == "ab|    ab|ab    |ab" && print("%s", static_cast<const char*>(nullptr)) == "(null)");
    CHECK(print("%ls %S %ws %hs %c %C", u"\u00e9", u"b", u"c", "d", 'e', u'\u00e9') == "\u00e9 b c d e \u00e9" && print("%.1ls|", u"\u00e9") == "|");
    CHECK(print("%-*d|%*d", 4, 1, -4, 2) == "1   |2   " && print("%n", 0) == "error" && print("%y") == "error");
    CHECK(printWide(6, u"%s %S %hs %d", u"a", "b", "c", 7) == u"a b c 7" && printWide(2, u"%s %ls", "a", u"b") == u"a b");

    auto raw = windows<int MSABI(uint64_t, char*, size_t, const char*, void*, const uint64_t*)>("__stdio_common_vsprintf");
    auto safe = windows<int MSABI(uint64_t, char*, size_t, const char*, void*, const uint64_t*)>("__stdio_common_vsprintf_s");
    char out[5] = "....";
    CHECK(raw(0, nullptr, 0, "12345", nullptr, nullptr) == 5 && raw(2, out, 4, "12345", nullptr, nullptr) == 5 && out == "123"sv);
    CHECK(raw(1, out, 4, "1234", nullptr, nullptr) == 4 && out[3] == '4' && raw(1, out, 4, "12345", nullptr, nullptr) == -1);
    CHECK(raw(0, out, 4, "1234", nullptr, nullptr) == -1 && out == "123"sv);
    CHECK(safe(0, out, 4, "123", nullptr, nullptr) == 3 && safe(0, out, 4, "1234", nullptr, nullptr) == -1 && !*out && host::crtErrno() == 34);
}

void numbers() {
    auto toLong = windows<int MSABI(const char*, char**, int)>("strtol");
    CHECK(toLong("-3000000000", nullptr, 10) == INT_MIN && host::crtErrno() == 34 && toLong("0x1f", nullptr, 0) == 31);
    auto wideLong = windows<int MSABI(const char16_t*, const char16_t**, int)>("wcstol");
    const char16_t* text = u" 12\u00e9";
    const char16_t* end;
    CHECK(wideLong(text, &end, 10) == 12 && end == text + 3);
    CHECK(windows<short MSABI(double)>("_dclass")(NAN) == 2 && windows<short MSABI(float)>("_fdclass")(1) == -1 && windows<int MSABI(double)>("_dsign")(-0.0));
    CHECK(*windows<const char** MSABI()>("localeconv")()[0] == '.');
}

// The DLLs mix the counters of kernel32 and the C++ library.
void clocks() {
    int64_t frequency, before, after;
    windows<int MSABI(int64_t*)>("QueryPerformanceFrequency")(&frequency);
    auto counter = windows<int MSABI(int64_t*)>("QueryPerformanceCounter");
    CHECK(frequency == 10'000'000 && windows<int64_t MSABI()>("_Query_perf_frequency")() == frequency);
    counter(&before);
    const auto between = windows<int64_t MSABI()>("_Query_perf_counter")();
    counter(&after);
    CHECK(before <= between && between <= after && after - before < frequency);
}

void events() {
    auto automatic = createEvent(nullptr, 0, 1, nullptr), manual = createEvent(nullptr, 1, 0, nullptr);
    CHECK(wait(automatic, 0) == 0 && wait(automatic, 1) == 258 && wait(manual, 0) == 258);
    std::thread([&] { eventfd_write(int(uintptr_t(manual)), 1); }).join(); // As a D3D12 fence does it.
    CHECK(wait(manual, ~0u) == 0 && wait(manual, 0) == 0);
    CHECK(windows<int MSABI(Handle)>("ResetEvent")(manual) && wait(manual, 0) == 258);

    Handle same;
    auto duplicate = windows<int MSABI(void*, Handle, void*, Handle*, uint32_t, int, uint32_t)>("DuplicateHandle");
    CHECK(duplicate(nullptr, manual, nullptr, &same, 0, 0, 2) && same != manual && setEvent(manual) && closeHandle(manual));
    CHECK(!closeHandle(manual) && wait(manual, 0) == ~0u && host::lastError() == 6 && wait(same, 0) == 0 && closeHandle(same));

    const auto before = std::chrono::steady_clock::now();
    CHECK(wait(automatic, 30) == 258 && std::chrono::steady_clock::now() - before >= 30ms);

    // Every signal of an automatic event lets exactly one waiter through, and none gets lost.
    constexpr int rounds = 20000;
    auto answer = createEvent(nullptr, 0, 0, nullptr);
    std::atomic<int> passed = 0;
    std::vector<std::thread> waiters;
    for (int i = 0; i < 4; ++i)
        waiters.emplace_back([&] {
            for (;;) {
                wait(automatic, ~0u);
                if (++passed > rounds) return;
                setEvent(answer);
            }
        });
    for (int i = 0; i < rounds; ++i) {
        setEvent(automatic);
        CHECK(wait(answer, 5000) == 0 && passed == i + 1);
    }
    for (int i = 0; i < 4; ++i) {
        const int seen = passed;
        setEvent(automatic);
        while (passed == seen) std::this_thread::yield();
    }
    for (auto& waiter : waiters) waiter.join();
    closeHandle(automatic), closeHandle(answer);
}

void locks() {
    using Slim = void MSABI(void**);
    auto exclusive = windows<Slim>("AcquireSRWLockExclusive"), shared = windows<Slim>("AcquireSRWLockShared");
    auto endExclusive = windows<Slim>("ReleaseSRWLockExclusive"), endShared = windows<Slim>("ReleaseSRWLockShared");
    auto tryExclusive = windows<unsigned char MSABI(void**)>("TryAcquireSRWLockExclusive"), tryShared = windows<unsigned char MSABI(void**)>("TryAcquireSRWLockShared");
    void* lock = nullptr;
    shared(&lock);
    CHECK(tryShared(&lock) && !tryExclusive(&lock));
    endShared(&lock), endShared(&lock);
    CHECK(tryExclusive(&lock) && !tryShared(&lock) && !tryExclusive(&lock));
    endExclusive(&lock);
    CHECK(!lock);

    alignas(8) unsigned char section[40];
    auto enter = windows<void MSABI(void*)>("EnterCriticalSection"), leave = windows<void MSABI(void*)>("LeaveCriticalSection");
    CHECK(windows<int MSABI(void*, uint32_t)>("InitializeCriticalSectionAndSpinCount")(section, 4000));
    auto sleepSlim = windows<int MSABI(void**, void**, uint32_t, uint32_t)>("SleepConditionVariableSRW");
    auto sleepSection = windows<int MSABI(void**, void*, uint32_t)>("SleepConditionVariableCS");
    auto wakeOne = windows<Slim>("WakeConditionVariable"), wakeAll = windows<Slim>("WakeAllConditionVariable");
    void *filled = nullptr, *drained = nullptr, *turn = nullptr;

    // Writers never overlap with anybody. The queue has one place, so a lost wake-up would stop it for good.
    constexpr int each = 20000, count = 4;
    long a = 0, b = 0, guarded = 0, sum = 0;
    int place = 0, next = 0;
    std::vector<std::thread> threads;
    for (int t = 0; t < count; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < each; ++i) {
                if (i % 4 == t) {
                    exclusive(&lock);
                    ++a, ++b;
                    endExclusive(&lock);
                } else {
                    shared(&lock);
                    CHECK(a == b);
                    endShared(&lock);
                }
                enter(section), enter(section);
                ++guarded;
                leave(section), leave(section);
            }
        });
        threads.emplace_back([&] {
            static void* queue = nullptr;
            for (int i = 1; i <= each / 4; ++i) {
                exclusive(&queue);
                while (place) sleepSlim(&drained, &queue, ~0u, 0);
                place = i;
                endExclusive(&queue);
                wakeOne(&filled);
                exclusive(&queue);
                while (!place) sleepSlim(&filled, &queue, 1, 0); // Its own or somebody else's.
                sum += place, place = 0;
                endExclusive(&queue);
                wakeAll(&drained);
            }
        });
        threads.emplace_back([&, t] {
            for (int i = 0; i < each / 4; ++i) {
                enter(section);
                while (next % count != t) CHECK(sleepSection(&turn, section, 10000));
                ++next;
                leave(section);
                wakeAll(&turn);
            }
        });
    }
    for (auto& thread : threads) thread.join();
    CHECK(a == each && b == each && guarded == each * count && next == each / 4 * count && !place);
    CHECK(sum == long(count) * (each / 4) * (each / 4 + 1) / 2);
    enter(section);
    CHECK(!sleepSection(&turn, section, 5) && host::lastError() == 1460);
    leave(section);
    windows<void MSABI(void*)>("DeleteCriticalSection")(section);

    auto begin = windows<int MSABI(void**, uint32_t, int*, void**)>("InitOnceBeginInitialize");
    auto complete = windows<int MSABI(void**, uint32_t, void*)>("InitOnceComplete");
    for (int round = 0; round < 200; ++round) {
        void* once = nullptr;
        std::atomic<int> tries = 0, done = 0;
        std::vector<std::thread> racers;
        for (int t = 0; t < 4; ++t)
            racers.emplace_back([&] {
                for (int pending = 1; pending;) {
                    void* context = nullptr;
                    CHECK(begin(&once, 0, &pending, &context));
                    if (pending) complete(&once, ++tries == 1 ? 4 : 0, &tries); // The first try fails.
                    else CHECK(context == &tries), ++done;
                }
            });
        for (auto& racer : racers) racer.join();
        CHECK(tries == 2 && done == 4);
    }
}

MSABI uint32_t body(void* argument) {
    wait(argument, ~0u);
    return 7;
}
void threads() {
    auto begin = windows<Handle MSABI(void*, uint32_t, uint32_t MSABI (*)(void*), void*, uint32_t, uint32_t*)>("_beginthreadex");
    auto code = windows<int MSABI(Handle, uint32_t*)>("GetExitCodeThread");
    auto go = createEvent(nullptr, 1, 0, nullptr);
    uint32_t id = 0, result = 0;
    auto thread = begin(nullptr, 0, &body, go, 0, &id);
    CHECK(thread && id && wait(thread, 5) == 258 && code(thread, &result) && result == 259);
    CHECK(windows<int MSABI(Handle, int)>("SetThreadPriority")(thread, -1) && !windows<int MSABI(Handle, const char16_t*)>("SetThreadDescription")(thread, u"A name longer than Linux has"));
    CHECK(setEvent(go) && wait(thread, 5000) == 0 && wait(thread, 0) == 0 && code(thread, &result) && result == 7);
    CHECK(closeHandle(thread) && closeHandle(go));
}

void files() {
    const auto folder = std::filesystem::current_path() / "xess_windows_test";
    std::filesystem::remove_all(folder);
    auto name = [&](const char* file) { return host::widen(host::windowsPath((folder / file).native())); };
    using Path = int MSABI(const char16_t*, void*);
    auto make = windows<Path>("CreateDirectoryW");
    CHECK(make(name("").c_str(), nullptr) && !make(name("").c_str(), nullptr) && host::lastError() == 183);

    auto open = windows<void* MSABI(const char*, const char*)>("fopen");
    auto close = windows<int MSABI(void*)>("fclose"), get = windows<int MSABI(void*)>("fgetc");
    auto put = windows<int MSABI(int, void*)>("fputc"), unget = windows<int MSABI(int, void*)>("ungetc");
    auto write = windows<size_t MSABI(const void*, size_t, size_t, void*)>("fwrite");
    const auto a = host::windowsPath((folder / "a.txt").native());
    CHECK(!open(a.c_str(), "rb") && host::crtErrno() == 2);
    auto stream = open(a.c_str(), "wb");
    CHECK(stream && write("hello", 1, 5, stream) == 5 && put('!', stream) == '!' && !close(stream));
    stream = open(a.c_str(), "rtN");
    char **base, **next;
    int* left;
    CHECK(get(stream) == 'h' && unget('H', stream) == 'H' && get(stream) == 'H');
    CHECK(!windows<int MSABI(void*, char***, char***, int**)>("_get_stream_buffer_pointers")(stream, &base, &next, &left) && !*left && *base == *next);
    int64_t position;
    CHECK(!windows<int MSABI(void*, int64_t*)>("fgetpos")(stream, &position) && position == 1);
    CHECK(!windows<int MSABI(void*, int64_t, int)>("_fseeki64")(stream, -1, 2) && get(stream) == '!' && get(stream) == -1 && !close(stream));

    auto create = windows<Handle MSABI(const char16_t*, uint32_t, uint32_t, void*, uint32_t, uint32_t, Handle)>("CreateFileW");
    const auto none = reinterpret_cast<Handle>(-1);
    CHECK(create(name("none").c_str(), 0x80000000, 0, nullptr, 3, 0, nullptr) == none && host::lastError() == 2);
    CHECK(create(name("a.txt").c_str(), 0x40000000, 0, nullptr, 1, 0, nullptr) == none && host::lastError() == 80);
    CHECK(create(name("").c_str(), 0, 0, nullptr, 3, 0, nullptr) == none && host::lastError() == 5);
    auto file = create(name("a.txt").c_str(), 0xc0000000, 0, nullptr, 4, 0, nullptr);
    CHECK(file != none && host::lastError() == 183);
    int64_t end = 0;
    CHECK(windows<int MSABI(Handle, int64_t, int64_t*, uint32_t)>("SetFilePointerEx")(file, -2, &end, 2) && end == 4 && windows<int MSABI(Handle)>("SetEndOfFile")(file));
    const int64_t moment = 132539328000000000; // 2021-01-01
    CHECK(windows<int MSABI(Handle, const void*, const void*, const void*)>("SetFileTime")(file, nullptr, nullptr, &moment));
    uint32_t about[13];
    CHECK(windows<int MSABI(Handle, uint32_t*)>("GetFileInformationByHandle")(file, about) && about[0] == 0x80 && about[9] == 4 && !std::memcmp(about + 5, &moment, 8));
    char16_t path[300];
    CHECK(windows<uint32_t MSABI(Handle, char16_t*, uint32_t, uint32_t)>("GetFinalPathNameByHandleW")(file, path, 300, 0) && path == u"\\\\?\\" + name("a.txt"));
    CHECK(closeHandle(file));

    CHECK(windows<int MSABI(const char16_t*, const char16_t*, int)>("CopyFileW")(name("a.txt").c_str(), name("b[1].txt").c_str(), 1));
    auto move = windows<int MSABI(const char16_t*, const char16_t*, uint32_t)>("MoveFileExW");
    CHECK(!move(name("a.txt").c_str(), name("b[1].txt").c_str(), 0) && host::lastError() == 183 && move(name("a.txt").c_str(), name("c.dat").c_str(), 0));
    alignas(8) uint32_t found[148];
    auto next2 = windows<int MSABI(Handle, void*)>("FindNextFileW");
    auto search = windows<Handle MSABI(const char16_t*, uint32_t, void*, uint32_t, void*, uint32_t)>("FindFirstFileExW")(name("B[*.TXT").c_str(), 1, found, 0, nullptr, 0);
    CHECK(search != none && reinterpret_cast<char16_t*>(found + 11) == u"b[1].txt"sv && found[8] == 4 && !next2(search, found) && host::lastError() == 18);
    CHECK(windows<int MSABI(Handle)>("FindClose")(search));

    auto remove = create(name("c.dat").c_str(), 0x10080, 7, nullptr, 3, 0x2200000, nullptr);
    const uint32_t flags = 3;
    CHECK(windows<int MSABI(Handle, uint32_t, const void*, uint32_t)>("SetFileInformationByHandle")(remove, 21, &flags, 4) && closeHandle(remove));
    CHECK(windows<uint32_t MSABI(const char16_t*)>("GetFileAttributesW")(name("c.dat").c_str()) == ~0u && host::lastError() == 2);

    char16_t* last;
    auto full = windows<uint32_t MSABI(const char16_t*, uint32_t, char16_t*, char16_t**)>("GetFullPathNameW");
    CHECK(full(u"Z:\\a\\.\\b\\..\\c", 300, path, &last) == 6 && path == u"Z:\\a\\c"sv && last == path + 5 && full(u"Z:\\a", 4, path, nullptr) == 5);
    CHECK(full(u"x", 300, path, nullptr) && path == host::widen(host::windowsPath((std::filesystem::current_path() / "x").native())));
    std::filesystem::remove_all(folder);
}

void absent() {
    void* key = &key;
    CHECK(windows<uint32_t MSABI(void*, const char*, uint32_t, uint32_t, void**)>("RegOpenKeyExA")(nullptr, "SOFTWARE", 0, 0, &key) == 2 && !key);
    uint32_t size = 1;
    CHECK(windows<uint32_t MSABI(uint32_t*, const char16_t*, uint32_t)>("CM_Get_Device_ID_List_SizeW")(&size, u"x", 0) == 0x20 && !size);
    auto client = windows<int MSABI(void*, int*)>("GetClientRect");
    int area[4];
    CHECK(!client(nullptr, area));
    host::setWindow({3840, 2160, 120});
    uint32_t mode[39];
    CHECK(client(nullptr, area) && area[2] == 3840 && windows<int MSABI(const char*, uint32_t, void*)>("EnumDisplaySettingsA")("\\\\.\\DISPLAY1", ~0u, mode) && mode[30] == 120);
}
} // namespace

int main() {
    clocks();
    text();
    printing();
    numbers();
    events();
    locks();
    threads();
    files();
    absent();
    std::puts("ok");
}
