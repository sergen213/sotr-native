// The DLL that tests/host.cpp loads. Made without any Windows headers or libraries.
typedef unsigned int u32;
typedef unsigned long long u64;
#define EXPORT __declspec(dllexport)
#define IMPORT __declspec(dllimport)

IMPORT int provided(int);
IMPORT int absent(int);
IMPORT int delayed(int);
IMPORT int delayedAbsent(int);
IMPORT u32 GetCurrentThreadId(void);

// Thread data, as Microsoft's C runtime declares it.
u32 _tls_index;
#pragma section(".tls", read, write)
__declspec(allocate(".tls")) char _tls_start = 0;
#pragma section(".tls$ZZZ", read, write)
__declspec(allocate(".tls$ZZZ")) char _tls_end = 0;
static __declspec(thread) int perThread = 40;
static __declspec(thread) int zeroed[64];

EXPORT int attached, threadsSeen, threadsGone, callbacks;
static void __stdcall onThread(void* base, u32 reason, void* reserved) { callbacks += reason == 1; }
typedef void(__stdcall* Callback)(void*, u32, void*);
static const Callback callbackList[] = {onThread, 0};
const struct {
    void *begin, *end, *index;
    const Callback* callbacks;
    u32 zeros, flags;
} _tls_used = {&_tls_start, &_tls_end, &_tls_index, callbackList, 0, 0};

// Large enough that the loader leaves its pages in the file. The pointer into it needs a relocation.
EXPORT const unsigned char table[1 << 20] = {[0] = 1, [4095] = 2, [70000] = 3, [(1 << 20) - 1] = 4};
static const unsigned char* const into = table + 70000;

EXPORT int sum(void) { return table[0] + table[4095] + *into + table[(1 << 20) - 1]; }
EXPORT int thread(void) { return ++perThread + zeroed[63]; }
EXPORT int import(int x) { return provided(x) + delayed(x); }
EXPORT int trap(int x) { return absent(x); }
EXPORT int delayTrap(int x) { return delayedAbsent(x); }

#define GS __attribute__((address_space(256)))
static u64 stackBase(void) { return *(volatile u64 GS*)8; }
static u64 stackLimit(void) { return *(volatile u64 GS*)16; }
EXPORT int onStack(void) {
    volatile char here[20000]; // More than a page, so the compiler calls __chkstk.
    here[0] = here[19999] = 1;
    return (u64)here > stackLimit() && (u64)here < stackBase() && here[0];
}
// Microsoft's stack probe: rax holds the size and stays as it is.
__attribute__((naked)) void __chkstk(void) {
    __asm__("push %rcx; push %rax; lea 24(%rsp), %rcx; sub %rax, %rcx; mov %gs:16, %rax; cmp %rax, %rcx; jae 1f; int3; 1: pop %rax; pop %rcx; ret");
}
// Stands for the delay-load helper of the C runtime, which picks what the late import then calls.
static int fallback(int x) { return x + 100; }
void* __delayLoadHelper2(const void* descriptor, void** slot) { return fallback; }
int _fltused;

int __stdcall DllMain(void* base, u32 reason, void* reserved) {
    if (reason == 1) attached = callbacks == 1 && GetCurrentThreadId();
    if (reason == 2) ++threadsSeen;
    if (reason == 3) ++threadsGone;
    return 1;
}
