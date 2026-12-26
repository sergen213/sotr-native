#pragma once
#include "internal.hpp"

#include <atomic>
#include <string>
#include <string_view>

// What host.cpp, win32.cpp and crt.cpp share.
namespace sotr::host {
using DllMain = int32_t MSABI (*)(void* base, uint32_t reason, void* reserved);

struct Module {
    enum State { starting, ready, failed };
    Image image;
    std::string path; // Linux, absolute.
    std::string name; // The file name in lower case.
    DllMain entry = nullptr;
    const DllMain* tlsCallbacks = nullptr; // Ends with null.
    std::span<const uint8_t> tlsTemplate;
    size_t tlsSize = 0; // The template and its zeros. 0 without thread data.
    std::atomic<State> state = starting;
    std::atomic<bool> threadCalls = true; // Cleared by DisableThreadLibraryCalls.
};
std::span<Module* const> modules(); // Every mapped DLL, in load order. Entries never go away.
Module* moduleAt(uintptr_t address);

void* standIn(const char* name); // Null when nobody provides it.

bool tracing(); // SOTR_TRACE=1, as in the layer.

// UTF-16 with Windows' 16-bit wchar_t. Bad input becomes U+FFFD.
std::string narrow(std::u16string_view);
std::u16string widen(std::string_view);
inline std::string narrow(const char16_t* s) { return s ? narrow(std::u16string_view(s)) : std::string(); }

// Linux's root is drive Z:, as people know it from Wine. Other drives do not exist.
std::string windowsPath(std::string_view linuxPath);
std::string linuxPath(std::string_view windowsPath);
} // namespace sotr::host
