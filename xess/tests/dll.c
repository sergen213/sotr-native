// The DLL that tests/host.cpp loads. Made without any Windows headers or libraries.
typedef unsigned int u32;
typedef unsigned long long u64;
#define EXPORT __declspec(dllexport)
#define IMPORT __declspec(dllimport)

IMPORT int provided(int);
IMPORT int numbered(int); // This one and the next are imported by number.
IMPORT int unknown(int);
IMPORT int absent(int);
IMPORT int delayed(int);
IMPORT int delayedAbsent(int);
IMPORT u32 GetCurrentThreadId(void);

// Thread data as Microsoft's compiler makes it: a template, and an index into the array at GS:0x58.
u32 _tls_index;
__attribute__((section(".tls$AAA"))) char tlsStart = 0;
__attribute__((section(".tls$MMM"))) int perThread = 40;
__attribute__((section(".tls$ZZZ"))) char tlsEnd = 0;
static char* threadData(void) {
    char** all;
    __asm__("mov %%gs:0x58, %0" : "=r"(all));
    return all[_tls_index];
}
#define MINE(variable) (*(volatile __typeof__(variable)*)(threadData() + ((char*)&(variable) - &tlsStart)))
#define ZEROED (*(volatile int*)(threadData() + (&tlsEnd - &tlsStart) + 60))

EXPORT volatile int attached, threadsSeen, threadsGone, callbacks, inside, overlaps;
static void onThread(void* base, u32 reason, void* reserved) { callbacks += reason == 1; }
typedef void (*Callback)(void*, u32, void*);
static const Callback callbackList[] = {onThread, 0};
const struct {
    void *begin, *end, *index;
    const Callback* callbacks;
    u32 zeros, flags;
} _tls_used = {&tlsStart, &tlsEnd, &_tls_index, callbackList, 128, 0};

// Large enough that the loader leaves its pages in the file. The pointer into it needs a relocation.
EXPORT const unsigned char table[1 << 20] = {[0] = 1, [4095] = 2, [70000] = 3, [(1 << 20) - 1] = 4};
static const unsigned char* const volatile into = table + 70000;

EXPORT int sum(void) { return table[0] + table[4095] + *into + table[(1 << 20) - 1]; }
EXPORT int thread(void) { return ++MINE(perThread) + ZEROED; }
EXPORT int import(int x) { return provided(x) + delayed(x) + numbered(x); }
EXPORT int trap(int x) { return absent(x); }
EXPORT int trapNumber(int x) { return unknown(x); }
EXPORT int delayTrap(int x) { return delayedAbsent(x); }

// Counts in thread data and calls out in between. 0 when nobody else got in the way.
EXPORT int work(int rounds) {
    const int before = MINE(perThread);
    const u32 self = GetCurrentThreadId();
    int wrong = 0;
    for (int i = 0; i < rounds; ++i) {
        ++MINE(perThread);
        wrong += provided(i) != 2 * i || GetCurrentThreadId() != self;
    }
    return wrong + (MINE(perThread) != before + rounds);
}

EXPORT int onStack(void) {
    volatile char here[20000];
    u64 base, limit;
    __asm__("mov %%gs:8, %0; mov %%gs:16, %1" : "=r"(base), "=r"(limit));
    here[0] = here[19999] = 1;
    return (u64)here > limit && (u64)here < base && here[0];
}

EXPORT u32 floatControl(void) {
    u32 value;
    __asm__("stmxcsr %0" : "=m"(value));
    return value;
}
// Changes how the thread rounds and does not get to put it back.
EXPORT int disturb(void) {
    const u32 vector = 0x7f80;
    const unsigned short x87 = 0x0c7f;
    __asm__("ldmxcsr %0; fldcw %1" : : "m"(vector), "m"(x87));
    return absent(1);
}

// Fills every register that a callee must keep, calls out, and counts the ones that came back different.
// The function it calls gets `callback` and calls back into the DLL.
__attribute__((used)) static int callback(int x) { return provided(x) + 1; }
__asm__(".section .drectve\n .ascii \" -export:registers\"\n"
        ".text\n.globl registers\nregisters:\n"
        ".irp r, rbx,rbp,rsi,rdi,r12,r13,r14,r15\n push %\\r\n .endr\n"
        "sub $200, %rsp\n"
        "stmxcsr 28(%rsp)\n movl $0x3f80, 24(%rsp)\n ldmxcsr 24(%rsp)\n" // Rounds down.
        ".irp n, 6,7,8,9,10,11,12,13,14,15\n movups %xmm\\n, 32+16*(\\n-6)(%rsp)\n mov $0x5a5a00+\\n, %eax\n movd %eax, %xmm\\n\n"
        " pshufd $0, %xmm\\n, %xmm\\n\n .endr\n"
        ".irp r, rbx,rbp,rsi,rdi,r12,r13,r14,r15\n lea \\r\\()_mark(%rip), %\\r\n .endr\n"
        "lea callback(%rip), %rcx\n call *__imp_clobber(%rip)\n"
        "xor %edx, %edx\n"
        ".irp r, rbx,rbp,rsi,rdi,r12,r13,r14,r15\n lea \\r\\()_mark(%rip), %rax\n cmp %rax, %\\r\n setne %al\n movzbl %al, %eax\n add %eax, %edx\n .endr\n"
        ".irp n, 6,7,8,9,10,11,12,13,14,15\n mov $0x5a5a00+\\n, %eax\n movd %eax, %xmm0\n pshufd $0, %xmm0, %xmm0\n pcmpeqd %xmm\\n, %xmm0\n"
        " pmovmskb %xmm0, %eax\n cmp $0xffff, %eax\n setne %al\n movzbl %al, %eax\n add %eax, %edx\n movups 32+16*(\\n-6)(%rsp), %xmm\\n\n .endr\n"
        "stmxcsr 24(%rsp)\n mov 24(%rsp), %eax\n and $0xffc0, %eax\n cmp $0x3f80, %eax\n setne %al\n movzbl %al, %eax\n add %eax, %edx\n"
        "pushf\n pop %rax\n shr $10, %eax\n and $1, %eax\n add %eax, %edx\n" // The direction flag must be clear.
        "ldmxcsr 28(%rsp)\n mov %edx, %eax\n add $200, %rsp\n"
        ".irp r, r15,r14,r13,r12,rdi,rsi,rbp,rbx\n pop %\\r\n .endr\n ret\n"
        ".irp r, rbx,rbp,rsi,rdi,r12,r13,r14,r15\n \\r\\()_mark: .byte 0\n .endr\n");

// Stands for the delay-load helper of the C runtime, which picks what the late import then calls.
static int fallback(int x) { return x + 100; }
void* __delayLoadHelper2(const void* descriptor, void** slot) { return fallback; }

int DllMain(void* base, u32 reason, void* reserved) {
    overlaps += __atomic_fetch_add(&inside, 1, __ATOMIC_SEQ_CST) != 0; // Windows runs one of these at a time.
    if (reason == 1) attached = callbacks == 1 && GetCurrentThreadId();
    if (reason == 2) ++threadsSeen;
    if (reason == 3) ++threadsGone;
    __atomic_fetch_sub(&inside, 1, __ATOMIC_SEQ_CST);
    return 1;
}
