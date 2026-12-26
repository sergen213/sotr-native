#pragma once
#include "../win32.hpp"

#include <cstdio>
#include <cstdlib>

#define CHECK(condition) \
    ((condition) ? void() : (std::printf("%s:%d: %s\n", __FILE__, __LINE__, #condition), std::exit(1)))

using namespace sotr;
// A stand-in, as a DLL would import it.
template <class F> F* windows(const char* name) {
    auto found = host::standIn(name);
    if (!found) std::printf("no %s\n", name), std::exit(1);
    return reinterpret_cast<F*>(found);
}
