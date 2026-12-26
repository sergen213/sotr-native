#pragma once
#include "internal.hpp"

#include <atomic>
#include <forward_list>
#include <memory>
#include <string>
#include <string_view>

// What host.cpp, win32.cpp, files.cpp, crt.cpp and stdio.cpp share.
namespace sotr::host {
#define ENTRY(function) {#function, reinterpret_cast<void*>(&function)}
std::span<const Export> fileExports();  // files.cpp: files and folders of kernel32 and shlwapi.
std::span<const Export> stdioExports(); // stdio.cpp: FILE and printf of the C runtime.

using DllMain = int32_t MSABI (*)(void* base, uint32_t reason, void* reserved);

struct Module {
    enum State { starting, ready, failed };
    Image image;
    std::string path; // Linux, absolute.
    std::string name; // The file name in lower case.
    uint32_t copy = 0;
    DllMain entry = nullptr;
    const DllMain* tlsCallbacks = nullptr; // Ends with null.
    std::span<const uint8_t> tlsTemplate;
    size_t tlsSize = 0; // The template and its zeros. 0 without thread data.
    std::forward_list<std::string> numbered; // Names of imports by number, for the traps.
    std::atomic<State> state = starting;
    std::atomic<bool> threadCalls = true; // Cleared by DisableThreadLibraryCalls.
};
std::span<Module* const> modules(); // Every mapped DLL, in load order. Entries never go away.
Module* moduleAt(uintptr_t address);
const uint8_t* resources(const Module&); // The root of its resource directory, or null.

void* standIn(const char* name); // Null when nobody provides it.

// SOTR_XESS_TRACE=1 prints what the DLLs load, look up and ask for in vain.
bool tracing();
[[gnu::format(printf, 1, 2)]] void trace(const char* format, ...);

enum Error : uint32_t { // Windows' error codes
    errorInvalidFunction = 1,
    errorFileNotFound = 2,
    errorPathNotFound = 3,
    errorTooManyFiles = 4,
    errorAccessDenied = 5,
    errorInvalidHandle = 6,
    errorNotEnoughMemory = 8,
    errorNoMoreFiles = 18,
    errorGenFailure = 31,
    errorNotSupported = 50,
    errorFileExists = 80,
    errorInvalidParameter = 87,
    errorCallNotImplemented = 120,
    errorInsufficientBuffer = 122,
    errorModuleNotFound = 126,
    errorProcedureNotFound = 127,
    errorAlreadyExists = 183,
    errorInvalidAddress = 487,
    errorNoUnicodeTranslation = 1113,
    errorNotFound = 1168,
    errorTimeout = 1460,
    errorResourceNotFound = 1814,
};
// Sets the thread's last error and returns `result`. The default names the stand-in that calls it.
template <class T> T failed(uint32_t error, T result, std::string_view about = "", const char* function = __builtin_FUNCTION()) {
    trace("%s(%.*s) failed with %u", function, int(about.size()), about.data(), error);
    lastError() = error;
    return result;
}

// UTF-16 with Windows' 16-bit wchar_t. Bad input becomes U+FFFD.
std::string narrow(std::u16string_view);
std::u16string widen(std::string_view);
inline std::string narrow(const char16_t* s) { return s ? narrow(std::u16string_view(s)) : std::string(); }

// Linux's root is drive Z:, as people know it from Wine. Other drives do not exist.
std::string windowsPath(std::string_view linuxPath);
std::string linuxPath(std::string_view windowsPath);

// Puts the thread's floating point control back, also when a DLL's call ends in the middle.
struct FloatState {
    uint32_t vector;
    uint16_t x87;
    FloatState() { asm("stmxcsr %0; fnstcw %1" : "=m"(vector), "=m"(x87)); }
    ~FloatState() { asm("ldmxcsr %0; fldcw %1; cld" : : "m"(vector), "m"(x87)); }
    FloatState(const FloatState&) = delete;
};

// What a handle stands for. Its number is that of a Linux file descriptor, never 0, and CloseHandle closes it.
struct Handle {
    enum Kind { event, thread, file } kind;
    bool manual = false; // Stays signalled after a wait. Threads do.
    struct Thread {
        std::atomic<uint32_t> id, result = 259; // STILL_ACTIVE
    };
    std::shared_ptr<Thread> running = {};
    std::string path = {}; // Files: to rename, change or delete them by.
    bool temporary = false; // Files: delete on close.
};
void* addHandle(int descriptor, Handle); // Takes the descriptor. Null after setting the last error if it is below 0.
int descriptorOf(void* handle, Handle* out = nullptr); // -1 after setting the last error when it is none of ours.

// The game's window, for the DLLs that ask user32 about it. Until it is set, those questions fail.
struct Window {
    uint32_t width, height, hertz;
};
void setWindow(Window);

int crtError(int linuxErrno); // In Microsoft's numbers, for crtErrno().
// fopen of the DLLs' C runtime. Only its own functions understand the result.
void* openStream(const std::string& path, const char* mode);
} // namespace sotr::host
