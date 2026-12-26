// Reads a root signature that we encode by hand, the way a Windows DLL asks for it.
#include "../root_signature.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

// Interface pointers as the DLL sees them: the first word leads to the table of functions.
using Create = int(MSABI*)(const void*, size_t, const void*, void**);
using Release = uint32_t(MSABI*)(void*);
using Describe = const uint8_t*(MSABI*)(void*);
template <class T> T at(const uint8_t* p, size_t offset) {
    T value;
    std::memcpy(&value, p + offset, sizeof(T));
    return value;
}

std::vector<uint32_t> container(uint32_t version) {
    std::vector<uint32_t> body{version, 3, 24, 1, 0, 7}; // Three parameters from byte 24, one sampler, flags 7.
    body.insert(body.end(), {0, 5, 60, 1, 0, 68, 2, 1, 80}); // A table, constants and a constant buffer.
    body.insert(body.end(), {2, 88});                        // 60: two ranges at 88.
    body.insert(body.end(), {3, 1, 9});                      // 68: b3 in space 1, nine numbers.
    body.insert(body.end(), {4, 2});                         // 80: b4 in space 2. Version 1.1 has flags here, unread.
    for (uint32_t range : {0, 1}) {
        body.insert(body.end(), {range, 10 + range, 20 + range, 30 + range});
        if (version == 2) body.push_back(4);
        body.push_back(40 + range);
    }
    body[4] = uint32_t(body.size()) * 4;
    for (uint32_t i = 0; i < 13; ++i) body.push_back(100 + i);

    std::vector<uint32_t> out{0x43425844, 0, 0, 0, 0, 1, 0, 2, 40, 52}; // Two parts, at 40 and at 52.
    out.insert(out.end(), {0x54415453, 4, 0});                          // "STAT", in the way.
    out.insert(out.end(), {0x30535452, uint32_t(body.size()) * 4});     // "RTS0".
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

int main() {
    const auto create = reinterpret_cast<Create>(sotr::rootSignatureExports()[0].address);
    const uint8_t id[]{0x7b, 0x64, 0xab, 0x34, 0xc8, 0x3c, 0xac, 0x46, 0x84, 0x1b, 0xc0, 0x96, 0x56, 0x45, 0xc0, 0x46}, other[16]{};
    for (uint32_t version : {1, 2}) {
        const auto file = container(version);
        const size_t size = file.size() * 4;
        void* object{};
        CHECK(create(file.data(), size, id, &object) == 0 && object);
        void** functions = *static_cast<void***>(object);
        const auto* d = reinterpret_cast<Describe>(functions[3])(object);
        CHECK(at<uint32_t>(d, 0) == 3 && at<uint32_t>(d, 16) == 1 && at<uint32_t>(d, 32) == 7);
        const auto* p = at<const uint8_t*>(d, 8);
        CHECK(at<uint32_t>(p, 0) == 0 && at<uint32_t>(p, 8) == 2 && at<uint32_t>(p, 24) == 5);
        const auto* ranges = at<const uint8_t*>(p, 16);
        for (uint32_t i = 0; i < 2; ++i)
            for (uint32_t n = 0; n < 5; ++n) CHECK(at<uint32_t>(ranges, i * 20 + n * 4) == n * 10 + i);
        CHECK(at<uint32_t>(p, 32) == 1 && at<uint32_t>(p, 40) == 3 && at<uint32_t>(p, 44) == 1 && at<uint32_t>(p, 48) == 9);
        CHECK(at<uint32_t>(p, 64) == 2 && at<uint32_t>(p, 72) == 4 && at<uint32_t>(p, 76) == 2 && at<uint32_t>(p, 88) == 1);
        const auto* sampler = at<const uint8_t*>(d, 24);
        CHECK(at<uint32_t>(sampler, 0) == 100 && at<uint32_t>(sampler, 48) == 112);
        CHECK(reinterpret_cast<Release>(functions[1])(object) == 2);
        CHECK(reinterpret_cast<Release>(functions[2])(object) == 1 && reinterpret_cast<Release>(functions[2])(object) == 0);

        CHECK(create(file.data(), size, other, &object) == int(0x80004002) && !object);
        for (size_t cut = 0; cut < size; ++cut) { // Every byte matters, and none beyond the end is read.
            const std::vector<uint8_t> part(reinterpret_cast<const uint8_t*>(file.data()), reinterpret_cast<const uint8_t*>(file.data()) + cut);
            CHECK(create(part.data(), cut, id, &object) < 0 && !object);
        }
    }
}
