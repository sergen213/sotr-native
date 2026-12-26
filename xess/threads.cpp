#include "exceptions.hpp"
#include "win32.hpp"

#include <cerrno>
#include <climits>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <linux/futex.h>
#include <mutex>
#include <sched.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

// The part of msvcp140 behind std::mutex, condition_variable, thread and chrono, and the work queue of the
// PPL tasks. The objects live in the DLLs' memory with Microsoft's sizes; what is inside is ours alone.
namespace sotr::host {
namespace {
enum Result : int { success, noMemory, timedOut, busy, failure }; // _Thrd_result

struct Time { // _timespec64: seconds since 1970.
    int64_t seconds;
    int32_t nanoseconds;
};
constexpr int64_t second = 1'000'000'000;
int64_t now(clockid_t clock) {
    timespec t;
    clock_gettime(clock, &t);
    return t.tv_sec * second + t.tv_nsec;
}
uint32_t threadId() { // What GetCurrentThreadId says, without a system call each time.
    static thread_local const uint32_t id = uint32_t(gettid());
    return id;
}
int futex(std::atomic<uint32_t>& word, int operation, uint32_t value, const timespec* limit = nullptr) {
    return int(syscall(SYS_futex, &word, operation | FUTEX_PRIVATE_FLAG, value, limit, nullptr, FUTEX_BITSET_MATCH_ANY));
}

struct Mutex { // _Mtx_internal_imp_t
    enum : int { plain = 1, recursive = 0x100 };
    int type;
    uint64_t unused;
    std::atomic<uint32_t> state; // 0: free, 1: taken, 2: taken and somebody waits.
    uint8_t rest[52];
    std::atomic<uint32_t> owner;
    int count;

    bool tryTake() {
        uint32_t open = 0;
        return state.compare_exchange_strong(open, 1, std::memory_order_acquire);
    }
    void take() {
        if (tryTake()) return;
        while (state.exchange(2, std::memory_order_acquire)) futex(state, FUTEX_WAIT, 2);
    }
    void give() {
        if (state.exchange(0, std::memory_order_release) == 2) futex(state, FUTEX_WAKE, 1);
    }
};
static_assert(sizeof(Mutex) == 80 && offsetof(Mutex, state) == 16 && offsetof(Mutex, owner) == 72);

struct Condition { // _Cnd_internal_imp_t
    uint64_t unused;
    std::atomic<uint32_t> wakes; // A wait ends when this has moved on.
    uint8_t rest[60];
};
static_assert(sizeof(Condition) == 72);

MSABI void _Mtx_init_in_situ(Mutex* mutex, int type) {
    new (mutex) Mutex{type, 0, 0, {}, ~0u, 0};
}
MSABI void _Mtx_destroy_in_situ(Mutex*) {}
Result lock(Mutex& mutex, bool wait) {
    const uint32_t self = threadId();
    if (mutex.owner.load(std::memory_order_relaxed) == self) {
        // Only a recursive mutex can be locked twice. Microsoft counts for plain ones as well.
        if (!(mutex.type & (Mutex::recursive | Mutex::plain))) return busy;
        mutex.count++;
        return success;
    }
    if (wait)
        mutex.take();
    else if (!mutex.tryTake())
        return busy;
    mutex.owner.store(self, std::memory_order_relaxed);
    mutex.count = 1;
    return success;
}
MSABI int _Mtx_lock(Mutex* mutex) { return lock(*mutex, true); }
MSABI int _Mtx_trylock(Mutex* mutex) { return lock(*mutex, false); }
MSABI int _Mtx_unlock(Mutex* mutex) {
    if (!--mutex->count) {
        mutex->owner.store(~0u, std::memory_order_relaxed);
        mutex->give();
    }
    return success;
}
MSABI int _Mtx_current_owns(Mutex* mutex) {
    return mutex->owner.load(std::memory_order_relaxed) == threadId();
}

MSABI void _Cnd_init_in_situ(Condition* condition) {
    new (condition) Condition{};
}
MSABI void _Cnd_destroy_in_situ(Condition*) {}
MSABI int _Cnd_broadcast(Condition* condition) {
    condition->wakes++;
    futex(condition->wakes, FUTEX_WAKE, INT_MAX);
    return success;
}
MSABI int _Cnd_timedwait(Condition* condition, Mutex* mutex, const Time* until) {
    const uint32_t seen = condition->wakes;
    const int count = std::exchange(mutex->count, 0);
    mutex->owner.store(~0u, std::memory_order_relaxed);
    mutex->give();
    timespec limit;
    if (until) limit = {std::max<int64_t>(until->seconds, 0), until->seconds < 0 ? 0 : until->nanoseconds};
    const bool late = futex(condition->wakes, FUTEX_WAIT_BITSET | FUTEX_CLOCK_REALTIME, seen, until ? &limit : nullptr) && errno == ETIMEDOUT;
    mutex->take();
    mutex->owner.store(threadId(), std::memory_order_relaxed);
    mutex->count = count;
    return late ? timedOut : success;
}
MSABI int _Cnd_wait(Condition* condition, Mutex* mutex) { return _Cnd_timedwait(condition, mutex, nullptr); }

// std::notify_all_at_thread_exit and the promises that become ready at a thread's end.
struct AtExit {
    uint32_t thread;
    Condition* condition;
    Mutex* mutex;
    int* ready;
};
struct AtExits {
    std::mutex lock;
    std::vector<AtExit> list;
};
AtExits& atExits() {
    static AtExits& all = *new AtExits; // Never destroyed: threads can outlive static objects.
    return all;
}
MSABI void _Cnd_register_at_thread_exit(Condition* condition, Mutex* mutex, int* ready) {
    std::lock_guard guard(atExits().lock);
    atExits().list.push_back({threadId(), condition, mutex, ready});
}
MSABI void _Cnd_unregister_at_thread_exit(Mutex* mutex) {
    std::lock_guard guard(atExits().lock);
    std::erase_if(atExits().list, [&](const AtExit& e) { return e.mutex == mutex; });
}
MSABI void _Cnd_do_broadcast_at_thread_exit() {
    std::lock_guard guard(atExits().lock);
    std::erase_if(atExits().list, [](const AtExit& e) {
        if (e.thread != threadId()) return false;
        if (e.ready) *e.ready = 1;
        _Cnd_broadcast(e.condition);
        _Mtx_unlock(e.mutex);
        return true;
    });
}

struct ThreadHandle { // _Thrd_t
    void* handle;
    uint32_t id;
};
template <class F>
F* windows(const char* name) {
    return reinterpret_cast<F*>(standIn(name));
}
MSABI uint32_t _Thrd_id() { return threadId(); }
MSABI int _Thrd_join(ThreadHandle thread, int* result) {
    static auto* const wait = windows<uint32_t MSABI(void*, uint32_t)>("WaitForSingleObject");
    static auto* const exitCode = windows<int MSABI(void*, uint32_t*)>("GetExitCodeThread");
    static auto* const close = windows<int MSABI(void*)>("CloseHandle");
    if (wait(thread.handle, ~0u) == ~0u) return failure;
    uint32_t code;
    if (result) {
        if (!exitCode(thread.handle, &code)) return failure;
        *result = int(code);
    }
    return close(thread.handle) ? success : failure;
}
MSABI void _Thrd_sleep(const Time* until) {
    const timespec limit{until->seconds, until->nanoseconds};
    while (clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &limit, nullptr) == EINTR) {}
}
MSABI void _Thrd_yield() { sched_yield(); }
MSABI int64_t _Xtime_get_ticks() { return now(CLOCK_REALTIME) / 100; }
// As QueryPerformanceCounter. Windows counts in 10 MHz since 2018, and libxell.dll waits forever with other units.
MSABI int64_t _Query_perf_counter() { return now(CLOCK_MONOTONIC) / 100; }
MSABI int64_t _Query_perf_frequency() { return second / 100; }

// The work queue. Work may wait for other work, so there is always a thread for the next piece.
struct Chore { // _Threadpool_chore
    void* work; // Null: not scheduled.
    void MSABI (*function)(void*);
    void* data;
};
struct Pool {
    std::mutex lock;
    std::condition_variable wake;
    std::deque<Chore> queue;
    size_t idle = 0;

    static Pool& get() {
        static Pool& pool = *new Pool; // Never destroyed: its threads run until the process ends.
        return pool;
    }
    void run() {
        std::unique_lock guard(lock);
        for (;;) {
            idle++;
            const bool found = wake.wait_for(guard, std::chrono::seconds(10), [&] { return !queue.empty(); });
            idle--;
            if (!found) return;
            Chore chore = queue.front();
            queue.pop_front();
            guard.unlock();
            guarded([](void* p) { // The chore itself may be gone before its function returns.
                const auto& chore = *static_cast<Chore*>(p);
                chore.function(chore.data);
            }, &chore);
            guard.lock();
        }
    }
};
MSABI int scheduleChore(Chore* chore) {
    Pool& pool = Pool::get();
    std::lock_guard guard(pool.lock);
    if (pool.idle <= pool.queue.size()) {
        try {
            std::thread([&pool] { pool.run(); }).detach();
        } catch (const std::system_error&) {
            return errorNotEnoughMemory;
        }
    }
    chore->work = &pool;
    pool.queue.push_back(*chore);
    pool.wake.notify_one();
    return 0;
}
MSABI void releaseChore(Chore* chore) { chore->work = nullptr; }
} // namespace

std::span<const Export> threadExports() {
    static const Export table[]{
        ENTRY(_Mtx_init_in_situ), ENTRY(_Mtx_destroy_in_situ), ENTRY(_Mtx_lock), ENTRY(_Mtx_trylock), ENTRY(_Mtx_unlock),
        ENTRY(_Mtx_current_owns), ENTRY(_Cnd_init_in_situ), ENTRY(_Cnd_destroy_in_situ), ENTRY(_Cnd_broadcast),
        ENTRY(_Cnd_wait), ENTRY(_Cnd_timedwait), ENTRY(_Cnd_register_at_thread_exit), ENTRY(_Cnd_unregister_at_thread_exit),
        ENTRY(_Cnd_do_broadcast_at_thread_exit), ENTRY(_Thrd_id), ENTRY(_Thrd_join), ENTRY(_Thrd_sleep), ENTRY(_Thrd_yield),
        ENTRY(_Xtime_get_ticks), ENTRY(_Query_perf_counter), ENTRY(_Query_perf_frequency),
        {"?GetCurrentThreadId@platform@details@Concurrency@@YAJXZ", reinterpret_cast<void*>(&_Thrd_id)},
        {"?_Schedule_chore@details@Concurrency@@YAHPEAU_Threadpool_chore@12@@Z", reinterpret_cast<void*>(&scheduleChore)},
        {"?_Release_chore@details@Concurrency@@YAXPEAU_Threadpool_chore@12@@Z", reinterpret_cast<void*>(&releaseChore)},
    };
    return table;
}
} // namespace sotr::host
