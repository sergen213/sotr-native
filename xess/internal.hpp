#pragma once
#include "host.hpp"

#include <cstddef>

// Shared by the files that make up the host. Nothing outside xess/ includes this.
namespace sotr::host {
// One entry of a DLL's exception directory, all relative to the image.
struct RuntimeFunction {
    uint32_t begin, end, unwind;
};
struct Image {
    uint8_t* base;
    size_t size;
    std::span<const RuntimeFunction> functions; // Sorted by begin.
};
const Image* imageAt(uintptr_t address); // Null outside every loaded DLL. Any thread, no locks held after return.

uint32_t& lastError(); // GetLastError of this thread.
int& crtErrno();       // errno of the DLLs' C runtime, with Microsoft's numbers.

// Ends the current guarded() call. Without one the process stops with the reason.
[[noreturn]] void escape(const char* reason);

// The stand-ins, one table per file. Names are unique across the Windows DLLs that XeSS imports.
std::span<const Export> win32Exports();     // win32.cpp: kernel32, advapi32, setupapi, ole32, user32 and friends.
std::span<const Export> crtExports();       // crt.cpp: the Universal C Runtime.
std::span<const Export> exceptionExports(); // exceptions.cpp: SEH, vcruntime140, vcruntime140_1, exception_ptr.
std::span<const Export> streamExports();    // streams.cpp: the C++ library, msvcp140.
} // namespace sotr::host
