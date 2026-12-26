#pragma once
#include "internal.hpp"

// Raising Microsoft C++ exceptions from the stand-ins. Shared by exceptions.cpp and streams.cpp.
namespace sotr::host {
// The registers of a thread, laid out as Windows' CONTEXT because the DLLs read and write it.
struct alignas(16) Context {
    struct alignas(16) Xmm {
        uint64_t low, high;
    };
    uint64_t home[6];
    uint32_t flags, mxcsr;
    uint16_t segments[6];
    uint32_t eflags;
    uint64_t debug[6];
    uint64_t reg[16]; // In the order of the unwind codes: rax rcx rdx rbx rsp rbp rsi rdi r8...r15.
    uint64_t rip;
    uint8_t x87[0xA0];
    Xmm xmm[16];
    uint8_t vectors[0x230];
};
static_assert(sizeof(Context) == 0x4D0 && offsetof(Context, reg) == 0x78 && offsetof(Context, xmm) == 0x1A0);
enum Register { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9 };

// Defines the stand-in `name` as a stub that hands its caller's registers to `target(Context*)`. The target
// finds the arguments there, may throw into the caller, and otherwise returns to it with those registers.
#define SOTR_WITH_CONTEXT(name, target)                                                                               \
    extern "C" {                                                                                                      \
    [[gnu::visibility("hidden")]] void name();                                                                        \
    [[gnu::visibility("hidden"), gnu::used]] void target(sotr::host::Context*);                                       \
    }                                                                                                                 \
    asm(".pushsection .text\n.globl " #name "\n.hidden " #name "\n.type " #name ",@function\n" #name ":\n"             \
        "sub $0x4D8,%rsp\ncall sotr_save_context\nmov %rsp,%rdi\ncall " #target "\nmov %rsp,%rdi\n"                    \
        "jmp sotr_load_context\n.size " #name ",.-" #name "\n.popsection")

// std::exception as the DLLs lay it out, and the classes that the stand-ins throw themselves.
struct StdException {
    void* const* vtable;
    const char* text;
    bool owned;
};
// The larger ones: std::system_error, future_error and, without the category, regex_error.
struct StdError : StdException {
    int32_t value;
    const void* category;
};
struct StdClass {
    // `name` is Microsoft's decorated name. Every class has one parent at offset 0, down to std::exception.
    StdClass(const char* name, const StdClass* parent, void* copy, uint32_t size = sizeof(StdException));
    void* const* vtable() const { return table + 1; }

    static constexpr int depth = 6;
    struct Type {
        const void* vtable;
        char* undecorated;
        char name[48];
    } type{};
    struct Catchable {
        uint32_t properties, type;
        int32_t member, base, inBase;
        uint32_t size, copy;
    } catchable{};
    struct {
        int32_t count;
        uint32_t entries[depth];
    } catchables{};
    struct {
        uint32_t attributes, destroy, compatible, catchables;
    } thrown{};
    struct Base {
        uint32_t type, contained;
        int32_t member, base, inBase;
        uint32_t attributes, hierarchy;
    } base{};
    struct {
        uint32_t signature, attributes, count, bases;
    } hierarchy{};
    uint32_t bases[depth]{};
    struct {
        uint32_t signature, offset, constructor, type, hierarchy, self;
    } locator{};
    void* table[3]{}; // The locator, the destructor and what().
    const StdClass* parent;
};
extern StdClass badAlloc, badFunctionCall, lengthError, outOfRange, invalidArgument, systemError, iosFailure, futureError, regexError;

// Throws from the stand-in whose caller has these registers. The text is copied.
[[noreturn]] void throwStd(const Context* caller, const StdClass&, const char* text, int32_t value = 0, const void* category = nullptr);
[[noreturn]] void throwAgain(const Context* caller); // throw;
bool uncaughtException(); // A C++ exception of this thread is on its way to its handler.

struct ExceptionPointers { // std::exception_ptr: 16 bytes, of which only we know the meaning.
    struct Stored* stored = nullptr;
    void* unused = nullptr;
};
void forget(ExceptionPointers&);
[[noreturn]] void rethrow(const Context* caller, ExceptionPointers& taken); // Empties the pointer.

// Runs body(context), which calls into a DLL. An exception that the DLL does not catch lands in `caught`: false.
// escape() does not stop here, it still ends the guarded() call around this.
bool attempt(void (*body)(void*), void* context, ExceptionPointers& caught);
template <class F>
bool attempt(F&& body, ExceptionPointers& caught) {
    return attempt([](void* p) { (*static_cast<std::remove_reference_t<F>*>(p))(); }, &body, caught);
}
} // namespace sotr::host
