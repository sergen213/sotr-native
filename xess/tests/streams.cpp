#include "../win32.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#define CHECK(condition) \
    if (!(condition)) std::printf("line %d: %s\n", __LINE__, #condition), std::exit(1)

using namespace sotr;
namespace {
template <class F>
F* get(const char* name) {
    auto found = host::standIn(name);
    if (!found) std::printf("no %s\n", name), std::exit(1);
    return reinterpret_cast<F*>(found);
}

void threads() {
    alignas(16) uint8_t mutex[80], recursive[80], condition[72];
    auto init = get<void MSABI(void*, int)>("_Mtx_init_in_situ");
    auto lock = get<int MSABI(void*)>("_Mtx_lock"), tryLock = get<int MSABI(void*)>("_Mtx_trylock"), unlock = get<int MSABI(void*)>("_Mtx_unlock");
    auto owns = get<int MSABI(void*)>("_Mtx_current_owns");
    auto wait = get<int MSABI(void*, void*)>("_Cnd_wait");
    auto wake = get<int MSABI(void*)>("_Cnd_broadcast");
    init(mutex, 2);       // std::mutex
    init(recursive, 258); // std::recursive_mutex
    get<void MSABI(void*)>("_Cnd_init_in_situ")(condition);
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
    const int64_t ticks = get<int64_t MSABI()>("_Xtime_get_ticks")() + 200000; // 20 ms
    until = {ticks / 10000000, int32_t(ticks % 10000000 * 100)};
    lock(mutex);
    CHECK(get<int MSABI(void*, void*, void*)>("_Cnd_timedwait")(condition, mutex, &until) == 2 && owns(mutex));
    CHECK(get<int64_t MSABI()>("_Xtime_get_ticks")() >= ticks);
    unlock(mutex);
    get<void MSABI(void*)>("_Thrd_sleep")(&until); // Already past.
}

struct Chore {
    void* work;
    void MSABI (*function)(void*);
    void* data;
};
void tasks() {
    auto schedule = get<int MSABI(Chore*)>("?_Schedule_chore@details@Concurrency@@YAHPEAU_Threadpool_chore@12@@Z");
    auto release = get<void MSABI(Chore*)>("?_Release_chore@details@Concurrency@@YAXPEAU_Threadpool_chore@12@@Z");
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
} // namespace

int main() {
    threads();
    tasks();
    std::puts("ok");
}
