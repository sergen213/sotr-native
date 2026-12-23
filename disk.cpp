#include "disk.hpp"

#include <chrono>
#include <condition_variable>
#include <fcntl.h>
#include <mutex>
#include <thread>
#include <unistd.h>

namespace sotr {
namespace {
std::jthread reader;

void readEverySecond(std::stop_token stop) {
    // Bypass the page cache, or the disk never sees the read. File systems without direct access keep the old behaviour.
    const int file = open("/proc/self/exe", O_RDONLY | O_DIRECT | O_CLOEXEC);
    if (file < 0) return;
    alignas(4096) char block[4096];
    std::mutex mutex;
    std::condition_variable_any tick;
    std::unique_lock lock(mutex);
    while (!stop.stop_requested() && pread(file, block, sizeof(block), 0) > 0)
        tick.wait_for(lock, stop, std::chrono::seconds(1), [] { return false; });
    close(file);
}
} // namespace

// Both calls hold layer.cpp's effects lock.
void keepDiskAwake(bool on) {
    if (!on) reader = {};
    else if (!reader.joinable()) reader = std::jthread(readEverySecond);
}
} // namespace sotr
