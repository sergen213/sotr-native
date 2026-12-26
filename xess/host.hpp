#pragma once
#include <cstdint>
#include <span>
#include <type_traits>

// Runs unmodified Windows x86-64 DLLs inside this native process: a PE loader and the Windows
// functions that Intel's XeSS DLLs import. No Wine. The DLLs are never patched, only bound.
namespace sotr::host {
#define MSABI __attribute__((ms_abi))

// A function with Microsoft's calling convention, or a data object.
struct Export {
    const char* name;
    void* address;
};

struct Module; // Lives until the process ends.
// A Linux path. Null after printing the reason. Loads a file once, or once more for each other number: a DLL that
// does its work only once per process has its own data in every copy.
Module* load(const char* path, uint32_t copy = 0);
void* symbol(Module*, const char* name); // Null when the DLL does not export it.
// Answers imports and GetProcAddress by function name, whichever DLL is asked. Call it before load().
void provide(std::span<const Export>);

// Every thread needs this before it runs code of a DLL. Cheap after the first time.
void enterThread();

// Runs body(context) on this thread. An exception that the DLL does not catch itself ends it early: false.
bool guarded(void (*body)(void*), void* context);

// The way to call into a DLL. Returns `failed` when an exception escaped.
template <class R, class... A>
R call(R failed, R(MSABI* function)(A...), std::type_identity_t<A>... args) {
    auto body = [&] { failed = function(args...); };
    guarded([](void* p) { (*static_cast<decltype(body)*>(p))(); }, &body);
    return failed;
}
} // namespace sotr::host
